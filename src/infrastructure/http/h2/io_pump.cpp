#include "io_pump.h"

#include <algorithm>
#include <array>
#include <span>
#include <utility>

#include "coro/cancel_scope.h"
#include "coro/cancelled.h"
#include "coro/notification.hpp"
#include "coro/scope.hpp"
#include "infrastructure/http/h2/session.h"
#include "infrastructure/http/h2/stream_table.h"
#include "infrastructure/network/transport/step_stream.h"

namespace http::detail {

namespace {

constexpr std::size_t READ_BUFFER_SIZE = 16U * 1024U;
constexpr std::size_t MAX_NONBLOCKING_ROUNDS = 64U;

}  // namespace

H2IoPump::H2IoPump(net::StepStream& stream, H2Session& session, H2StreamTable& table) noexcept
    : stream_(stream), session_(session), table_(table) {}

H2IoPump::~H2IoPump() noexcept {
    notify_followers();
}

bool H2IoPump::probe_nonblocking() {
    struct WakeGuard {
        H2IoPump& self;

        ~WakeGuard() noexcept { self.wake_leader_if_needed(); }
    };

    const WakeGuard wake_guard{*this};

    if (transport_failed_ || !stream_.connected()) {
        return false;
    }
    if (has_pending_write()) {
        [[maybe_unused]] const auto flushed = flush_outbound();
    }
    if (!transport_failed_) {
        [[maybe_unused]] const auto drained = drain_inbound();
    }
    if (!transport_failed_) {
        [[maybe_unused]] const auto flushed = flush_outbound();
    }
    return is_usable();
}

void H2IoPump::wake_leader_if_needed() noexcept {
    if (!leader_active_) {
        return;
    }
    const bool stream_done = leader_stream_id_ > 0 && table_.is_completed(leader_stream_id_);
    const bool newly_writable = !leader_want_write_ && (has_pending_write() || session_.want_write());
    const bool session_stopped = !session_.want_read() && !session_.want_write() && !has_pending_write();
    if (stream_done || transport_failed_ || newly_writable || session_stopped) {
        ++wake_generation_;
        if (newly_writable) {
            leader_want_write_ = true;
        }
        if (leader_scope_ != nullptr) {
            leader_scope_->cancel();
        }
    }
}

void H2IoPump::wake_for_write() noexcept {
    ++wake_generation_;
    if (!leader_active_ || leader_scope_ == nullptr) {
        return;
    }
    const bool stream_done = leader_stream_id_ > 0 && table_.is_completed(leader_stream_id_);
    if (!leader_want_write_ || stream_done) {
        if (!leader_want_write_) {
            leader_want_write_ = true;
        }
        leader_scope_->cancel();
    }
}

void H2IoPump::notify_followers() noexcept {
    auto pending = std::move(followers_);
    followers_.clear();
    for (coro::Notification* note : pending) {
        note->notify();
    }
}

void H2IoPump::fail_transport(const Error& error) noexcept {
    if (!transport_failed_) {
        transport_failed_ = true;
    }
    ++wake_generation_;
    table_.fail_all(error, /*definitely_unprocessed=*/false);
    notify_followers();
    if (leader_scope_ != nullptr) {
        leader_scope_->cancel();
    }
}

bool H2IoPump::is_usable() const noexcept {
    return !transport_failed_ && stream_.connected() && session_.is_healthy();
}

void H2IoPump::best_effort_flush_nonblocking() noexcept {
    if (transport_failed_ || !stream_.connected()) {
        return;
    }
    try {
        [[maybe_unused]] const auto flushed = flush_outbound();
    } catch (...) {
        transport_failed_ = true;
    }
}

H2IoPump::FlushOutcome H2IoPump::flush_outbound() {
    FlushOutcome outcome{};
    for (std::size_t round = 0; round < MAX_NONBLOCKING_ROUNDS && !transport_failed_; ++round) {
        if (!has_pending_write()) {
            std::expected<std::span<const std::uint8_t>, Error> chunk;
            try {
                chunk = session_.next_outbound_chunk();
            } catch (...) {
                fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 OOM"});
                throw;
            }
            if (!chunk.has_value()) {
                fail_transport(chunk.error());
                return outcome;
            }
            if (chunk->empty()) {
                return outcome;
            }
            try {
                write_buf_.assign(chunk->begin(), chunk->end());
            } catch (...) {
                fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 OOM"});
                throw;
            }
            write_offset_ = 0;
        }

        const std::span<const std::uint8_t> remaining{write_buf_.data() + write_offset_,
                                                      write_buf_.size() - write_offset_};
        const net::StepResult res = stream_.try_write(remaining);
        switch (res.status) {
            case net::StepStatus::OK:
                if (res.bytes == 0) {
                    fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 zero-byte write"});
                    return outcome;
                }
                write_offset_ += res.bytes;
                if (write_offset_ >= write_buf_.size()) {
                    write_buf_.clear();
                    write_offset_ = 0;
                }
                break;
            case net::StepStatus::WANT_WRITE:
                outcome.want_write = true;
                return outcome;
            case net::StepStatus::WANT_READ:
                // OpenSSL requires retrying with the exact same (ptr, len) once readable.
                outcome.want_read = true;
                return outcome;
            case net::StepStatus::END_OF_STREAM:
                fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 peer closed connection during write"});
                return outcome;
            case net::StepStatus::CONNECTION_FAILED:
                fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 write failed"});
                return outcome;
        }
    }
    if (has_pending_write() || session_.want_write()) {
        outcome.want_write = true;
    }
    return outcome;
}

H2IoPump::DrainOutcome H2IoPump::drain_inbound() {
    DrainOutcome outcome{};
    std::array<std::uint8_t, READ_BUFFER_SIZE> buf{};
    for (std::size_t round = 0; round < MAX_NONBLOCKING_ROUNDS && !transport_failed_; ++round) {
        const net::StepResult res = stream_.try_read(buf);
        switch (res.status) {
            case net::StepStatus::OK: {
                if (res.bytes == 0) {
                    fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 zero-byte read"});
                    return outcome;
                }
                std::expected<void, Error> recvd;
                try {
                    recvd = session_.receive({buf.data(), res.bytes});
                } catch (...) {
                    fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 OOM"});
                    throw;
                }
                if (!recvd.has_value()) {
                    fail_transport(recvd.error());
                    return outcome;
                }
                break;
            }
            case net::StepStatus::WANT_READ:
                outcome.want_read = true;
                return outcome;
            case net::StepStatus::WANT_WRITE:
                outcome.want_write = true;
                return outcome;
            case net::StepStatus::END_OF_STREAM:
                fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 peer closed connection"});
                return outcome;
            case net::StepStatus::CONNECTION_FAILED:
                fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 read failed"});
                return outcome;
        }
    }
    if (session_.want_read()) {
        outcome.want_read = true;
    }
    return outcome;
}

coro::Task<void> H2IoPump::drive_until_stream_done(const std::int32_t stream_id) {
    struct LeaderGuard {
        H2IoPump& self;

        LeaderGuard(H2IoPump& pump, const std::int32_t active_stream_id) noexcept : self(pump) {
            self.leader_active_ = true;
            self.leader_stream_id_ = active_stream_id;
        }

        LeaderGuard(const LeaderGuard&) = delete;
        LeaderGuard& operator=(const LeaderGuard&) = delete;

        ~LeaderGuard() noexcept {
            self.leader_scope_ = nullptr;
            self.leader_active_ = false;
            self.leader_stream_id_ = 0;
            self.leader_want_write_ = false;
            self.notify_followers();
        }
    };

    struct ScopeGuard {
        H2IoPump& self;

        ScopeGuard(H2IoPump& pump, coro::CancelScope& scope) noexcept : self(pump) { self.leader_scope_ = &scope; }

        ScopeGuard(const ScopeGuard&) = delete;
        ScopeGuard& operator=(const ScopeGuard&) = delete;

        ~ScopeGuard() noexcept { self.leader_scope_ = nullptr; }
    };

    while (!table_.is_completed(stream_id)) {
        if (transport_failed_) {
            table_.fail_all(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 transport failed"}, false);
            co_return;
        }

        if (!leader_active_) {
            const LeaderGuard leader_guard{*this, stream_id};
            while (!table_.is_completed(stream_id) && !transport_failed_) {
                const auto flushed_before = flush_outbound();
                if (table_.is_completed(stream_id) || transport_failed_) {
                    break;
                }
                const auto drained = drain_inbound();
                if (table_.is_completed(stream_id) || transport_failed_) {
                    break;
                }
                const auto flushed_after = flush_outbound();
                if (table_.is_completed(stream_id) || transport_failed_) {
                    break;
                }

                // If another round already completed this stream or queued fresh writes,
                // keep looping without blocking unnecessarily.
                const bool need_read =
                    drained.want_read || flushed_before.want_read || flushed_after.want_read || session_.want_read();
                const bool need_write = drained.want_write || flushed_before.want_write || flushed_after.want_write ||
                                        has_pending_write() || session_.want_write();
                if (!need_read && !need_write) {
                    fail_transport(
                        Error{ErrorCode::CONNECTION_LOST, "HTTP/2 session closed before response completed"});
                    break;
                }

                const std::uint64_t start_gen = wake_generation_;
                leader_want_write_ = need_write;
                const auto scoped = co_await coro::with_cancel_scope(
                    [this, stream_id, need_read, need_write,
                     start_gen](coro::CancelScope& scope) -> coro::Task<std::expected<void, net::IoError>> {
                        const ScopeGuard scope_guard{*this, scope};
                        if (wake_generation_ != start_gen || table_.is_completed(stream_id) || transport_failed_) {
                            co_return std::expected<void, net::IoError>{};
                        }
                        co_return co_await stream_.wait_ready(need_read, need_write);
                    });

                leader_want_write_ = false;
                if (scoped.cancelled) {
                    continue;
                }
                if (!scoped->has_value()) {
                    fail_transport(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 socket wait failed"});
                    break;
                }
            }
            co_return;
        }

        coro::Notification note;
        followers_.push_back(&note);
        table_.set_waiter(stream_id, &note);
        try {
            co_await note.wait();
        } catch (const coro::Cancelled&) {
            table_.clear_waiter(stream_id, &note);
            std::erase(followers_, &note);
            throw;
        }
        table_.clear_waiter(stream_id, &note);
        std::erase(followers_, &note);
    }
}

}  // namespace http::detail
