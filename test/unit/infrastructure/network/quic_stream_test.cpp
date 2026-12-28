//
// Unit tests for generic QuicConnection / QuicStream contracts and the
// exchange_quic_stream() convenience helper using in-memory fakes.
//
// All concurrency ordering is established via explicit entry/state
// notifications and release gates — never sleeps or wall-clock assumptions.
//

#include "infrastructure/network/transport/quic_stream.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "coro/cancelled.h"
#include "coro/checkpoint.hpp"
#include "coro/clock.h"
#include "coro/loop.h"
#include "coro/notification.hpp"
#include "coro/run.hpp"
#include "coro/scope.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "infrastructure/network/transport/quic_exchange.hpp"
#include "infrastructure/network/transport/quic_options.h"

namespace {

class InMemoryQuicConnection;

/// Reusable loop-thread wait queue built on one-shot coro::Notification with a
/// monotonic generation counter so wakeups occurring between condition check
/// and coroutine start are never lost under FIFO task scheduling.
class WaitEvent {
public:
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

    [[nodiscard]] coro::Task<void> wait(const std::uint64_t observed_generation) {
        if (generation_ != observed_generation) {
            co_return;
        }
        coro::Notification note;
        waiters_.push_back(&note);
        try {
            co_await note.wait();
        } catch (const coro::Cancelled&) {
            std::erase(waiters_, &note);
            throw;
        }
        std::erase(waiters_, &note);
    }

    void notify_all() noexcept {
        ++generation_;
        auto waiters = std::move(waiters_);
        waiters_.clear();
        for (coro::Notification* waiter : waiters) {
            waiter->notify();
        }
    }

private:
    std::uint64_t generation_{0};
    std::vector<coro::Notification*> waiters_;
};

/// In-memory QuicStream fake exercising partial read/write, independent
/// half-close, reset, single-reader/single-writer enforcement, close wakeup,
/// and connection-close wakeup without sockets or OpenSSL.
class InMemoryQuicStream final : public net::QuicStream {
public:
    InMemoryQuicStream(InMemoryQuicConnection& conn, const std::uint64_t id, const net::QuicStreamType type,
                       const bool is_local, const std::size_t max_read_chunk = 4096,
                       const std::size_t max_write_chunk = 4096)
        : conn_(conn), id_(id), type_(type), max_read_chunk_(max_read_chunk), max_write_chunk_(max_write_chunk) {
        if (type_ == net::QuicStreamType::UNI) {
            if (is_local) {
                can_read_ = false;
            } else {
                can_write_ = false;
            }
        }
    }

    ~InMemoryQuicStream() noexcept override {
        assert(!read_in_progress_ && !write_in_progress_ &&
               "InMemoryQuicStream destroyed while a stream operation is still in progress");
        if (read_in_progress_ || write_in_progress_) {
            std::terminate();
        }
        close();
    }

    void push_rx(const std::span<const std::uint8_t> bytes) {
        rx_buf_.insert(rx_buf_.end(), bytes.begin(), bytes.end());
        rx_event_.notify_all();
    }

    void push_remote_fin() {
        remote_fin_queued_ = true;
        rx_event_.notify_all();
    }

    void push_remote_reset(const std::uint64_t code) {
        remote_reset_code_ = code;
        rx_event_.notify_all();
        tx_event_.notify_all();
    }

    void set_tx_blocked(const bool blocked) {
        tx_blocked_ = blocked;
        if (!blocked) {
            tx_event_.notify_all();
        }
    }

    void set_finish_blocked(const bool blocked) {
        finish_blocked_ = blocked;
        if (!blocked) {
            finish_event_.notify_all();
        }
    }

    [[nodiscard]] coro::Task<void> wait_finish_parked() {
        while (!finish_parked_) {
            const auto gen = finish_parked_event_.generation();
            co_await finish_parked_event_.wait(gen);
        }
    }

    void on_connection_closed(const std::optional<std::uint64_t> app_error = std::nullopt) noexcept {
        if (local_closed_ || both_finished()) {
            return;
        }
        conn_failed_ = true;
        conn_app_error_ = app_error;
        rx_event_.notify_all();
        tx_event_.notify_all();
    }

    [[nodiscard]] coro::Task<void> wait_read_parked() {
        while (!read_parked_) {
            const auto gen = read_parked_event_.generation();
            co_await read_parked_event_.wait(gen);
        }
    }

    [[nodiscard]] coro::Task<void> wait_write_parked() {
        while (!write_parked_) {
            const auto gen = write_parked_event_.generation();
            co_await write_parked_event_.wait(gen);
        }
    }

    [[nodiscard]] coro::Task<void> wait_local_fin() {
        while (!local_fin_) {
            const auto gen = local_fin_event_.generation();
            co_await local_fin_event_.wait(gen);
        }
    }

    [[nodiscard]] const std::vector<std::uint8_t>& sent_bytes() const noexcept { return tx_buf_; }

    [[nodiscard]] bool saw_local_fin() const noexcept { return local_fin_; }

    [[nodiscard]] std::optional<std::uint64_t> local_reset_code() const noexcept { return local_reset_code_; }

    coro::Task<std::expected<std::size_t, net::QuicStreamError>> read_some(std::span<std::uint8_t> buffer) override;

    coro::Task<std::expected<std::size_t, net::QuicStreamError>> send_some(std::span<const std::uint8_t> data) override;

    coro::Task<std::expected<void, net::QuicStreamError>> finish() override;

    coro::Task<std::expected<void, net::QuicStreamError>> reset(std::uint64_t app_error_code) override;

    void close() noexcept override;

    [[nodiscard]] std::uint64_t id() const noexcept override { return id_; }

    [[nodiscard]] net::QuicStreamType type() const noexcept override { return type_; }

    [[nodiscard]] net::QuicStreamState state() const noexcept override;

    [[nodiscard]] bool connected() const noexcept override;

private:
    class FlagGuard {
    public:
        explicit FlagGuard(bool& f) noexcept : flag_(f) { flag_ = true; }

        ~FlagGuard() noexcept { flag_ = false; }

        FlagGuard(const FlagGuard&) = delete;
        FlagGuard& operator=(const FlagGuard&) = delete;
        FlagGuard(FlagGuard&&) = delete;
        FlagGuard& operator=(FlagGuard&&) = delete;

    private:
        bool& flag_;
    };

    [[nodiscard]] bool both_finished() const noexcept {
        const bool r_done = !can_read_ || remote_fin_delivered_;
        const bool w_done = !can_write_ || local_fin_;
        return r_done && w_done;
    }

    InMemoryQuicConnection& conn_;
    std::uint64_t id_{0};
    net::QuicStreamType type_{net::QuicStreamType::BIDI};
    std::size_t max_read_chunk_{4096};
    std::size_t max_write_chunk_{4096};
    bool can_read_{true};
    bool can_write_{true};
    bool read_in_progress_{false};
    bool write_in_progress_{false};
    bool read_parked_{false};
    bool write_parked_{false};
    bool local_fin_{false};
    bool remote_fin_queued_{false};
    bool remote_fin_delivered_{false};
    bool local_closed_{false};
    bool local_reset_{false};
    bool conn_failed_{false};
    bool tx_blocked_{false};
    bool finish_blocked_{false};
    bool finish_parked_{false};
    std::optional<std::uint64_t> local_reset_code_;
    std::optional<std::uint64_t> remote_reset_code_;
    std::optional<std::uint64_t> conn_app_error_;
    std::deque<std::uint8_t> rx_buf_;
    std::vector<std::uint8_t> tx_buf_;
    WaitEvent rx_event_;
    WaitEvent tx_event_;
    WaitEvent finish_event_;
    WaitEvent read_parked_event_;
    WaitEvent write_parked_event_;
    WaitEvent finish_parked_event_;
    WaitEvent local_fin_event_;
};

class InMemoryQuicConnection final : public net::QuicConnection {
public:
    explicit InMemoryQuicConnection(net::QuicOptions options = {}, std::string_view alpn = "test-proto")
        : options_(options), alpn_(alpn) {}

    void set_max_open_streams(const std::size_t limit) noexcept { max_open_streams_ = limit; }

    void set_stream_chunks(const std::size_t read_chunk, const std::size_t write_chunk) noexcept {
        read_chunk_ = read_chunk;
        write_chunk_ = write_chunk;
    }

    [[nodiscard]] coro::Task<void> wait_open_parked() {
        while (!open_parked_) {
            const auto gen = open_parked_event_.generation();
            co_await open_parked_event_.wait(gen);
        }
    }

    [[nodiscard]] coro::Task<void> wait_accept_parked() {
        while (!accept_parked_) {
            const auto gen = accept_parked_event_.generation();
            co_await accept_parked_event_.wait(gen);
        }
    }

    [[nodiscard]] coro::Task<InMemoryQuicStream*> wait_stream_opened(const std::uint64_t sid) {
        while (find_stream(sid) == nullptr) {
            const auto gen = stream_opened_event_.generation();
            co_await stream_opened_event_.wait(gen);
        }
        co_return find_stream(sid);
    }

    InMemoryQuicStream* enqueue_incoming(const net::QuicStreamType type) {
        const std::uint64_t id = (type == net::QuicStreamType::BIDI ? next_remote_bidi_id_ : next_remote_uni_id_);
        if (type == net::QuicStreamType::BIDI) {
            next_remote_bidi_id_ += 4U;
        } else {
            next_remote_uni_id_ += 4U;
        }
        auto stream =
            std::make_unique<InMemoryQuicStream>(*this, id, type, /*is_local=*/false, read_chunk_, write_chunk_);
        auto* raw = stream.get();
        streams_.emplace(id, raw);
        incoming_queue_.push_back(std::move(stream));
        incoming_event_.notify_all();
        return raw;
    }

    InMemoryQuicStream* find_stream(const std::uint64_t id) noexcept {
        const auto it = streams_.find(id);
        return it == streams_.end() ? nullptr : it->second;
    }

    void unregister_stream(const std::uint64_t id, InMemoryQuicStream* stream) noexcept {
        const auto it = streams_.find(id);
        if (it != streams_.end() && it->second == stream) {
            streams_.erase(it);
            if (open_local_count_ > 0 && (id % 2U) == 0U) {
                --open_local_count_;
                stream_credit_event_.notify_all();
            }
        }
    }

    void fail_with_app_error(const std::uint64_t app_code) noexcept {
        connected_ = false;
        close_app_error_ = app_code;
        for (InMemoryQuicStream* stream : streams_ | std::views::values) {
            stream->on_connection_closed(app_code);
        }
        stream_credit_event_.notify_all();
        incoming_event_.notify_all();
    }

    coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
        co_await coro::checkpoint();
        connected_ = true;
        close_app_error_.reset();
        co_return {};
    }

    coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> open_stream(
        const net::QuicStreamType type) override {
        co_await coro::checkpoint();
        for (;;) {
            if (!connected_) {
                co_return std::unexpected(net::QuicStreamError::connection_failed(close_app_error_));
            }
            if (open_local_count_ < max_open_streams_) {
                const std::uint64_t id = (type == net::QuicStreamType::BIDI ? next_local_bidi_id_ : next_local_uni_id_);
                if (type == net::QuicStreamType::BIDI) {
                    next_local_bidi_id_ += 4U;
                } else {
                    next_local_uni_id_ += 4U;
                }
                ++open_local_count_;
                auto stream =
                    std::make_unique<InMemoryQuicStream>(*this, id, type, /*is_local=*/true, read_chunk_, write_chunk_);
                streams_.emplace(id, stream.get());
                stream_opened_event_.notify_all();
                co_return stream;
            }
            const auto gen = stream_credit_event_.generation();
            open_parked_ = true;
            open_parked_event_.notify_all();
            try {
                co_await stream_credit_event_.wait(gen);
            } catch (...) {
                open_parked_ = false;
                throw;
            }
            open_parked_ = false;
        }
    }

    coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> accept_stream() override {
        co_await coro::checkpoint();
        if (options_.incoming_streams != net::QuicIncomingStreamPolicy::ACCEPT) {
            co_return std::unexpected(net::QuicStreamError::incoming_streams_disabled());
        }
        for (;;) {
            if (!connected_) {
                co_return std::unexpected(net::QuicStreamError::connection_failed(close_app_error_));
            }
            if (!incoming_queue_.empty()) {
                auto stream = std::move(incoming_queue_.front());
                incoming_queue_.pop_front();
                co_return stream;
            }
            const auto gen = incoming_event_.generation();
            accept_parked_ = true;
            accept_parked_event_.notify_all();
            try {
                co_await incoming_event_.wait(gen);
            } catch (...) {
                accept_parked_ = false;
                throw;
            }
            accept_parked_ = false;
        }
    }

    void close() noexcept override {
        connected_ = false;
        for (InMemoryQuicStream* stream : streams_ | std::views::values) {
            stream->on_connection_closed(close_app_error_);
        }
        incoming_queue_.clear();
        stream_credit_event_.notify_all();
        incoming_event_.notify_all();
    }

    [[nodiscard]] bool connected() const noexcept override { return connected_; }

    [[nodiscard]] std::string_view selected_alpn() const noexcept override { return connected_ ? alpn_ : ""; }

private:
    net::QuicOptions options_;
    std::string_view alpn_;
    bool connected_{false};
    bool open_parked_{false};
    bool accept_parked_{false};
    std::optional<std::uint64_t> close_app_error_;
    std::size_t max_open_streams_{64};
    std::size_t open_local_count_{0};
    std::size_t read_chunk_{4096};
    std::size_t write_chunk_{4096};
    std::uint64_t next_local_bidi_id_{0};
    std::uint64_t next_local_uni_id_{2};
    std::uint64_t next_remote_bidi_id_{1};
    std::uint64_t next_remote_uni_id_{3};
    std::unordered_map<std::uint64_t, InMemoryQuicStream*> streams_;
    std::deque<std::unique_ptr<InMemoryQuicStream>> incoming_queue_;
    WaitEvent stream_credit_event_;
    WaitEvent incoming_event_;
    WaitEvent open_parked_event_;
    WaitEvent accept_parked_event_;
    WaitEvent stream_opened_event_;
};

coro::Task<std::expected<std::size_t, net::QuicStreamError>> InMemoryQuicStream::read_some(
    std::span<std::uint8_t> buffer) {
    co_await coro::checkpoint();
    if (read_in_progress_ || !can_read_) {
        co_return std::unexpected(net::QuicStreamError::invalid_state(id_));
    }
    if (local_closed_) {
        co_return std::unexpected(net::QuicStreamError::closed(id_));
    }
    if (local_reset_) {
        co_return std::unexpected(net::QuicStreamError::stream_reset(local_reset_code_, id_));
    }
    if (remote_reset_code_) {
        co_return std::unexpected(net::QuicStreamError::stream_reset(remote_reset_code_, id_));
    }
    if (remote_fin_delivered_) {
        co_return std::unexpected(net::QuicStreamError::end_of_stream(id_));
    }
    if (conn_failed_ || !conn_.connected()) {
        co_return std::unexpected(net::QuicStreamError::connection_failed(conn_app_error_, id_));
    }
    if (buffer.empty()) {
        co_return std::size_t{0};
    }

    const FlagGuard guard{read_in_progress_};
    for (;;) {
        co_await coro::checkpoint();
        if (local_closed_) {
            co_return std::unexpected(net::QuicStreamError::closed(id_));
        }
        if (local_reset_) {
            co_return std::unexpected(net::QuicStreamError::stream_reset(local_reset_code_, id_));
        }
        if (remote_reset_code_) {
            co_return std::unexpected(net::QuicStreamError::stream_reset(remote_reset_code_, id_));
        }
        if (conn_failed_ || !conn_.connected()) {
            co_return std::unexpected(net::QuicStreamError::connection_failed(conn_app_error_, id_));
        }
        if (!rx_buf_.empty()) {
            const std::size_t n = std::min({buffer.size(), rx_buf_.size(), max_read_chunk_});
            for (std::size_t i = 0; i < n; ++i) {
                buffer[i] = rx_buf_.front();
                rx_buf_.pop_front();
            }
            co_return n;
        }
        if (remote_fin_queued_) {
            remote_fin_delivered_ = true;
            co_return std::unexpected(net::QuicStreamError::end_of_stream(id_));
        }
        const auto gen = rx_event_.generation();
        const FlagGuard parked{read_parked_};
        read_parked_event_.notify_all();
        co_await rx_event_.wait(gen);
    }
}

coro::Task<std::expected<std::size_t, net::QuicStreamError>> InMemoryQuicStream::send_some(
    const std::span<const std::uint8_t> data) {
    co_await coro::checkpoint();
    if (write_in_progress_ || !can_write_) {
        co_return std::unexpected(net::QuicStreamError::invalid_state(id_));
    }
    if (local_closed_ || local_fin_) {
        co_return std::unexpected(net::QuicStreamError::closed(id_));
    }
    if (local_reset_) {
        co_return std::unexpected(net::QuicStreamError::stream_reset(local_reset_code_, id_));
    }
    if (remote_reset_code_) {
        co_return std::unexpected(net::QuicStreamError::stream_reset(remote_reset_code_, id_));
    }
    if (conn_failed_ || !conn_.connected()) {
        co_return std::unexpected(net::QuicStreamError::connection_failed(conn_app_error_, id_));
    }
    if (data.empty()) {
        co_return std::size_t{0};
    }

    const FlagGuard guard{write_in_progress_};
    for (;;) {
        co_await coro::checkpoint();
        if (local_closed_ || local_fin_) {
            co_return std::unexpected(net::QuicStreamError::closed(id_));
        }
        if (local_reset_) {
            co_return std::unexpected(net::QuicStreamError::stream_reset(local_reset_code_, id_));
        }
        if (remote_reset_code_) {
            co_return std::unexpected(net::QuicStreamError::stream_reset(remote_reset_code_, id_));
        }
        if (conn_failed_ || !conn_.connected()) {
            co_return std::unexpected(net::QuicStreamError::connection_failed(conn_app_error_, id_));
        }
        if (!tx_blocked_) {
            const std::size_t n = std::min(data.size(), max_write_chunk_);
            tx_buf_.insert(tx_buf_.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
            co_return n;
        }
        const auto gen = tx_event_.generation();
        const FlagGuard parked{write_parked_};
        write_parked_event_.notify_all();
        co_await tx_event_.wait(gen);
    }
}

coro::Task<std::expected<void, net::QuicStreamError>> InMemoryQuicStream::finish() {
    co_await coro::checkpoint();
    if (write_in_progress_ || !can_write_) {
        co_return std::unexpected(net::QuicStreamError::invalid_state(id_));
    }
    if (local_closed_) {
        co_return std::unexpected(net::QuicStreamError::closed(id_));
    }
    if (local_reset_) {
        co_return std::unexpected(net::QuicStreamError::stream_reset(local_reset_code_, id_));
    }
    if (remote_reset_code_) {
        co_return std::unexpected(net::QuicStreamError::stream_reset(remote_reset_code_, id_));
    }
    if (local_fin_) {
        co_return {};
    }
    if (conn_failed_ || !conn_.connected()) {
        co_return std::unexpected(net::QuicStreamError::connection_failed(conn_app_error_, id_));
    }
    const FlagGuard guard{write_in_progress_};
    while (finish_blocked_) {
        co_await coro::checkpoint();
        if (local_closed_) {
            co_return std::unexpected(net::QuicStreamError::closed(id_));
        }
        if (local_reset_) {
            co_return std::unexpected(net::QuicStreamError::stream_reset(local_reset_code_, id_));
        }
        if (remote_reset_code_) {
            co_return std::unexpected(net::QuicStreamError::stream_reset(remote_reset_code_, id_));
        }
        if (conn_failed_ || !conn_.connected()) {
            co_return std::unexpected(net::QuicStreamError::connection_failed(conn_app_error_, id_));
        }
        const auto gen = finish_event_.generation();
        const FlagGuard parked{finish_parked_};
        finish_parked_event_.notify_all();
        co_await finish_event_.wait(gen);
    }
    local_fin_ = true;
    local_fin_event_.notify_all();
    co_return {};
}

coro::Task<std::expected<void, net::QuicStreamError>> InMemoryQuicStream::reset(const std::uint64_t app_error_code) {
    co_await coro::checkpoint();
    if (app_error_code > net::MAX_QUIC_APP_ERROR_CODE) {
        co_return std::unexpected(net::QuicStreamError::invalid_state(id_));
    }
    if (local_closed_ || both_finished()) {
        co_return std::unexpected(net::QuicStreamError::closed(id_));
    }
    if (local_reset_) {
        co_return std::unexpected(net::QuicStreamError::stream_reset(local_reset_code_, id_));
    }
    if (remote_reset_code_) {
        co_return std::unexpected(net::QuicStreamError::stream_reset(remote_reset_code_, id_));
    }
    if (!can_write_ || local_fin_) {
        co_return std::unexpected(net::QuicStreamError::invalid_state(id_));
    }
    if (conn_failed_ || !conn_.connected()) {
        co_return std::unexpected(net::QuicStreamError::connection_failed(conn_app_error_, id_));
    }
    local_reset_ = true;
    local_reset_code_ = app_error_code;
    rx_event_.notify_all();
    tx_event_.notify_all();
    finish_event_.notify_all();
    conn_.unregister_stream(id_, this);
    co_return {};
}

void InMemoryQuicStream::close() noexcept {
    local_closed_ = true;
    rx_event_.notify_all();
    tx_event_.notify_all();
    finish_event_.notify_all();
    conn_.unregister_stream(id_, this);
}

net::QuicStreamState InMemoryQuicStream::state() const noexcept {
    if (local_closed_ || both_finished()) {
        return net::QuicStreamState::CLOSED;
    }
    if (local_reset_ || remote_reset_code_.has_value()) {
        return net::QuicStreamState::RESET;
    }
    if (conn_failed_ || !conn_.connected()) {
        return net::QuicStreamState::FAILED;
    }
    if (type_ == net::QuicStreamType::BIDI) {
        if (local_fin_ && !remote_fin_delivered_) {
            return net::QuicStreamState::HALF_CLOSED_LOCAL;
        }
        if (remote_fin_delivered_ && !local_fin_) {
            return net::QuicStreamState::HALF_CLOSED_REMOTE;
        }
    }
    return net::QuicStreamState::OPEN;
}

bool InMemoryQuicStream::connected() const noexcept {
    const auto s = state();
    return (s == net::QuicStreamState::OPEN || s == net::QuicStreamState::HALF_CLOSED_LOCAL ||
            s == net::QuicStreamState::HALF_CLOSED_REMOTE) &&
           conn_.connected();
}

TEST(QuicStreamTest, ReadWrite_EmptyBuffers_ReturnZeroAndObserveCancellation) {
    InMemoryQuicConnection conn;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        EXPECT_EQ(conn.selected_alpn(), "test-proto");

        auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(opened.has_value());
        auto& stream = **opened;

        const auto empty_r = co_await stream.read_some({});
        EXPECT_TRUE(empty_r.has_value());
        EXPECT_EQ(*empty_r, 0U);

        const auto empty_w = co_await stream.send_some({});
        EXPECT_TRUE(empty_w.has_value());
        EXPECT_EQ(*empty_w, 0U);

        EXPECT_TRUE((co_await stream.read_exact({})).has_value());
        EXPECT_TRUE((co_await stream.send_all({})).has_value());

        const auto cancelled_r = co_await coro::with_cancel_scope(
            [&](coro::CancelScope& scope) -> coro::Task<std::expected<std::size_t, net::QuicStreamError>> {
                scope.cancel();
                co_return co_await stream.read_some({});
            });
        EXPECT_TRUE(cancelled_r.cancelled);

        const auto cancelled_w = co_await coro::with_cancel_scope(
            [&](coro::CancelScope& scope) -> coro::Task<std::expected<std::size_t, net::QuicStreamError>> {
                scope.cancel();
                co_return co_await stream.send_some({});
            });
        EXPECT_TRUE(cancelled_w.cancelled);

        // On an ended or closed stream, empty reads/writes report lifecycle errors rather than 0.
        auto* raw = conn.find_stream(stream.id());
        EXPECT_NE(raw, nullptr);
        if (raw == nullptr) {
            co_return;
        }
        raw->push_remote_fin();
        std::array<std::uint8_t, 1> probe{};
        EXPECT_EQ((co_await stream.read_some(probe)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
        EXPECT_EQ((co_await stream.read_some({})).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
        EXPECT_TRUE((co_await stream.send_all_and_finish({})).has_value());
        EXPECT_EQ((co_await stream.send_some({})).error().code(), net::QuicStreamErrorCode::CLOSED);
    }());
}

TEST(QuicStreamTest, SendAllAndFinish_DefaultImpl_SendsChunksAndConcludes) {
    InMemoryQuicConnection conn;
    conn.set_stream_chunks(/*read_chunk=*/4, /*write_chunk=*/3);
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(opened.has_value());
        if (!opened) {
            co_return;
        }
        auto& stream = **opened;
        auto* raw = conn.find_stream(stream.id());
        EXPECT_NE(raw, nullptr);
        if (raw == nullptr) {
            co_return;
        }

        const std::vector<std::uint8_t> payload{1, 2, 3, 4, 5, 6, 7};
        EXPECT_TRUE((co_await stream.send_all_and_finish(payload)).has_value());
        EXPECT_EQ(raw->sent_bytes(), payload);
        EXPECT_TRUE(raw->saw_local_fin());
        EXPECT_EQ(stream.state(), net::QuicStreamState::HALF_CLOSED_LOCAL);
        // Empty idempotent repeat after FIN succeeds.
        EXPECT_TRUE((co_await stream.send_all_and_finish({})).has_value());
        // Non-empty call after FIN fails with CLOSED.
        const std::array<std::uint8_t, 1> extra{9};
        EXPECT_EQ((co_await stream.send_all_and_finish(extra)).error().code(), net::QuicStreamErrorCode::CLOSED);
    }());
}

TEST(QuicStreamTest, ReadExactAndSendAll_ShortChunks_CompleteAndReportMidStreamEof) {
    InMemoryQuicConnection conn;
    conn.set_stream_chunks(/*read_chunk=*/3, /*write_chunk=*/4);

    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(opened.has_value());
        auto& stream = **opened;
        auto* raw = conn.find_stream(stream.id());
        EXPECT_NE(raw, nullptr);

        // send_all absorbs 4-byte short writes.
        const std::vector<std::uint8_t> payload{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
        EXPECT_TRUE((co_await stream.send_all(payload)).has_value());
        EXPECT_EQ(raw->sent_bytes(), payload);

        // read_exact absorbs 3-byte short reads.
        raw->push_rx(std::span<const std::uint8_t>(payload).first(8));
        std::array<std::uint8_t, 8> exact_buf{};
        EXPECT_TRUE((co_await stream.read_exact(exact_buf)).has_value());
        EXPECT_EQ(std::vector<std::uint8_t>(exact_buf.begin(), exact_buf.end()),
                  std::vector<std::uint8_t>(payload.begin(), payload.begin() + 8));

        // read_exact returns END_OF_STREAM when peer finishes early.
        raw->push_rx(std::span<const std::uint8_t>(payload).subspan(8, 2));
        raw->push_remote_fin();
        std::array<std::uint8_t, 5> short_buf{};
        const auto truncated = co_await stream.read_exact(short_buf);
        EXPECT_FALSE(truncated.has_value());
        EXPECT_EQ(truncated.error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
        EXPECT_EQ(truncated.error().stream_id(), stream.id());
    }());
}

TEST(QuicStreamTest, FinishAndClose_HalfCloseStates_FollowIndependentLifecycle) {
    InMemoryQuicConnection conn;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());

        // Local FIN first -> HALF_CLOSED_LOCAL -> remote FIN -> CLOSED.
        {
            auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(opened.has_value());
            auto& s = **opened;
            auto* raw = conn.find_stream(s.id());
            EXPECT_EQ(s.state(), net::QuicStreamState::OPEN);
            EXPECT_TRUE(s.connected());

            EXPECT_TRUE((co_await s.finish()).has_value());
            EXPECT_EQ(s.state(), net::QuicStreamState::HALF_CLOSED_LOCAL);
            EXPECT_TRUE(s.connected());
            // Idempotent repeat finish().
            EXPECT_TRUE((co_await s.finish()).has_value());

            // Writing after finish() fails with CLOSED.
            const std::array<std::uint8_t, 2> extra{1, 2};
            const auto after_fin = co_await s.send_some(extra);
            EXPECT_FALSE(after_fin.has_value());
            EXPECT_EQ(after_fin.error().code(), net::QuicStreamErrorCode::CLOSED);

            // Receive side remains open until peer FIN.
            raw->push_rx(extra);
            raw->push_remote_fin();
            std::array<std::uint8_t, 2> rx{};
            EXPECT_TRUE((co_await s.read_exact(rx)).has_value());
            EXPECT_EQ(rx, extra);
            const auto eof = co_await s.read_some(rx);
            EXPECT_FALSE(eof.has_value());
            EXPECT_EQ(eof.error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
            EXPECT_EQ(s.state(), net::QuicStreamState::CLOSED);
            EXPECT_FALSE(s.connected());

            s.close();
            s.close();
        }

        // Remote FIN first -> HALF_CLOSED_REMOTE -> local FIN -> CLOSED.
        {
            auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(opened.has_value());
            auto& s = **opened;
            auto* raw = conn.find_stream(s.id());
            raw->push_remote_fin();

            std::array<std::uint8_t, 4> rx{};
            const auto eof = co_await s.read_some(rx);
            EXPECT_FALSE(eof.has_value());
            EXPECT_EQ(eof.error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
            EXPECT_EQ(s.state(), net::QuicStreamState::HALF_CLOSED_REMOTE);
            EXPECT_TRUE(s.connected());

            const std::array<std::uint8_t, 3> out{7, 8, 9};
            EXPECT_TRUE((co_await s.send_all(out)).has_value());
            EXPECT_TRUE((co_await s.finish()).has_value());
            EXPECT_EQ(s.state(), net::QuicStreamState::CLOSED);
            EXPECT_FALSE(s.connected());
        }
    }());
}

TEST(QuicStreamTest, ReadAndWrite_ConcurrentContract_EnforcesSingleReaderSingleWriter) {
    InMemoryQuicConnection conn;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(opened.has_value());
        auto& s = **opened;
        auto* raw = conn.find_stream(s.id());
        raw->set_tx_blocked(true);

        std::expected<std::size_t, net::QuicStreamError> first_read;
        std::expected<std::size_t, net::QuicStreamError> dup_read;
        std::expected<std::size_t, net::QuicStreamError> first_write;
        std::expected<std::size_t, net::QuicStreamError> dup_write;
        std::expected<void, net::QuicStreamError> dup_finish;

        std::array<std::uint8_t, 4> rbuf1{};
        std::array<std::uint8_t, 4> rbuf2{};
        const std::array<std::uint8_t, 4> wbuf{1, 2, 3, 4};

        auto do_read = [](net::QuicStream& st, std::span<std::uint8_t> buf,
                          std::expected<std::size_t, net::QuicStreamError>& out) -> coro::Task<void> {
            out = co_await st.read_some(buf);
        };
        auto do_write = [](net::QuicStream& st, std::span<const std::uint8_t> data,
                           std::expected<std::size_t, net::QuicStreamError>& out) -> coro::Task<void> {
            out = co_await st.send_some(data);
        };
        auto do_conflict_check = [](net::QuicStream& st, InMemoryQuicStream* raw_stream, std::span<std::uint8_t> buf,
                                    std::span<const std::uint8_t> data,
                                    std::expected<std::size_t, net::QuicStreamError>& out_r,
                                    std::expected<std::size_t, net::QuicStreamError>& out_w,
                                    std::expected<void, net::QuicStreamError>& out_f) -> coro::Task<void> {
            co_await raw_stream->wait_read_parked();
            co_await raw_stream->wait_write_parked();
            out_r = co_await st.read_some(buf);
            out_w = co_await st.send_some(data);
            out_f = co_await st.finish();
            raw_stream->push_rx(data);
            raw_stream->set_tx_blocked(false);
        };

        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(do_read(s, rbuf1, first_read));
            group.spawn(do_write(s, wbuf, first_write));
            group.spawn(do_conflict_check(s, raw, rbuf2, wbuf, dup_read, dup_write, dup_finish));
            co_return;
        });

        EXPECT_TRUE(first_read.has_value());
        if (first_read) {
            EXPECT_EQ(*first_read, 4U);
        }
        EXPECT_TRUE(first_write.has_value());
        if (first_write) {
            EXPECT_EQ(*first_write, 4U);
        }
        EXPECT_FALSE(dup_read.has_value());
        if (!dup_read) {
            EXPECT_EQ(dup_read.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
        }
        EXPECT_FALSE(dup_write.has_value());
        if (!dup_write) {
            EXPECT_EQ(dup_write.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
        }
        EXPECT_FALSE(dup_finish.has_value());
        if (!dup_finish) {
            EXPECT_EQ(dup_finish.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
        }
    }());
}

TEST(QuicStreamTest, CloseAndReset_PendingIo_WakeReaderWriterWithoutAffectingSibling) {
    InMemoryQuicConnection conn;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        auto s1_exp = co_await conn.open_stream(net::QuicStreamType::BIDI);
        auto s2_exp = co_await conn.open_stream(net::QuicStreamType::BIDI);
        auto sibling_exp = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(s1_exp.has_value() && s2_exp.has_value() && sibling_exp.has_value());
        auto& s1 = **s1_exp;
        auto& s2 = **s2_exp;
        auto& sibling = **sibling_exp;
        auto* raw1 = conn.find_stream(s1.id());
        auto* raw2 = conn.find_stream(s2.id());
        auto* raw_sib = conn.find_stream(sibling.id());
        raw1->set_tx_blocked(true);
        raw2->set_tx_blocked(true);

        std::array<std::uint8_t, 4> buf{};
        const std::array<std::uint8_t, 4> data{9, 8, 7, 6};
        std::expected<std::size_t, net::QuicStreamError> s1_read;
        std::expected<std::size_t, net::QuicStreamError> s1_write;
        std::expected<std::size_t, net::QuicStreamError> s2_read;
        std::expected<std::size_t, net::QuicStreamError> s2_write;
        std::expected<void, net::QuicStreamError> s2_reset_res;

        auto do_read = [](net::QuicStream& st, std::span<std::uint8_t> b,
                          std::expected<std::size_t, net::QuicStreamError>& out) -> coro::Task<void> {
            out = co_await st.read_some(b);
        };
        auto do_write = [](net::QuicStream& st, std::span<const std::uint8_t> d,
                           std::expected<std::size_t, net::QuicStreamError>& out) -> coro::Task<void> {
            out = co_await st.send_some(d);
        };
        auto do_close_and_reset = [](InMemoryQuicStream* r1, InMemoryQuicStream* r2, net::QuicStream& st1,
                                     net::QuicStream& st2,
                                     std::expected<void, net::QuicStreamError>& out_reset) -> coro::Task<void> {
            co_await r1->wait_read_parked();
            co_await r1->wait_write_parked();
            co_await r2->wait_read_parked();
            co_await r2->wait_write_parked();
            st1.close();
            out_reset = co_await st2.reset(0x55U);
        };

        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(do_read(s1, buf, s1_read));
            group.spawn(do_write(s1, data, s1_write));
            group.spawn(do_read(s2, buf, s2_read));
            group.spawn(do_write(s2, data, s2_write));
            group.spawn(do_close_and_reset(raw1, raw2, s1, s2, s2_reset_res));
            co_return;
        });

        EXPECT_FALSE(s1_read.has_value());
        if (!s1_read) {
            EXPECT_EQ(s1_read.error().code(), net::QuicStreamErrorCode::CLOSED);
        }
        EXPECT_FALSE(s1_write.has_value());
        if (!s1_write) {
            EXPECT_EQ(s1_write.error().code(), net::QuicStreamErrorCode::CLOSED);
        }

        EXPECT_TRUE(s2_reset_res.has_value());
        EXPECT_FALSE(s2_read.has_value());
        if (!s2_read) {
            EXPECT_EQ(s2_read.error().code(), net::QuicStreamErrorCode::STREAM_RESET);
            EXPECT_EQ(s2_read.error().app_error_code(), 0x55U);
        }
        EXPECT_FALSE(s2_write.has_value());
        if (!s2_write) {
            EXPECT_EQ(s2_write.error().code(), net::QuicStreamErrorCode::STREAM_RESET);
            EXPECT_EQ(s2_write.error().app_error_code(), 0x55U);
        }

        // Sibling stream and connection stay completely healthy.
        EXPECT_TRUE(conn.connected());
        EXPECT_TRUE(sibling.connected());
        raw_sib->push_rx(data);
        EXPECT_TRUE((co_await sibling.read_exact(buf)).has_value());
        EXPECT_EQ(buf, data);
    }());
}

TEST(QuicStreamTest, CloseConnection_PendingStreams_WakesAllWithAppError) {
    InMemoryQuicConnection conn;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        auto s1_exp = co_await conn.open_stream(net::QuicStreamType::BIDI);
        auto s2_exp = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(s1_exp.has_value() && s2_exp.has_value());
        auto* raw1 = conn.find_stream((*s1_exp)->id());
        auto* raw2 = conn.find_stream((*s2_exp)->id());
        std::array<std::uint8_t, 4> buf1{};
        std::array<std::uint8_t, 4> buf2{};
        std::expected<std::size_t, net::QuicStreamError> r1;
        std::expected<std::size_t, net::QuicStreamError> r2;

        auto do_read = [](net::QuicStream& st, std::span<std::uint8_t> b,
                          std::expected<std::size_t, net::QuicStreamError>& out) -> coro::Task<void> {
            out = co_await st.read_some(b);
        };
        auto do_fail = [](InMemoryQuicConnection& c, InMemoryQuicStream* rs1,
                          InMemoryQuicStream* rs2) -> coro::Task<void> {
            co_await rs1->wait_read_parked();
            co_await rs2->wait_read_parked();
            c.fail_with_app_error(0x99U);
        };

        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(do_read(**s1_exp, buf1, r1));
            group.spawn(do_read(**s2_exp, buf2, r2));
            group.spawn(do_fail(conn, raw1, raw2));
            co_return;
        });

        EXPECT_FALSE(r1.has_value());
        EXPECT_FALSE(r2.has_value());
        if (!r1) {
            EXPECT_EQ(r1.error().code(), net::QuicStreamErrorCode::CONNECTION_FAILED);
            EXPECT_EQ(r1.error().app_error_code(), 0x99U);
        }
        if (!r2) {
            EXPECT_EQ(r2.error().code(), net::QuicStreamErrorCode::CONNECTION_FAILED);
            EXPECT_EQ(r2.error().app_error_code(), 0x99U);
        }
        EXPECT_EQ((*s1_exp)->state(), net::QuicStreamState::FAILED);
        EXPECT_EQ((*s2_exp)->state(), net::QuicStreamState::FAILED);
    }());
}

TEST(QuicStreamTest, OpenStream_StreamLimit_WaitsForCreditAndSupportsTimeout) {
    InMemoryQuicConnection conn;
    conn.set_max_open_streams(1);
    coro::ManualClock clock;
    coro::Loop loop{clock};

    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        auto s1 = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(s1.has_value());

        // 1. Cancelling a blocked open_stream() on ManualClock propagates cancellation cleanly.
        const auto timed_out = co_await coro::with_timeout(
            std::chrono::milliseconds{20}, [&]() { return conn.open_stream(net::QuicStreamType::BIDI); });
        EXPECT_TRUE(timed_out.timed_out);
        EXPECT_EQ(clock.now(), coro::TimePoint{std::chrono::milliseconds{20}});

        // 2. Closing s1 after open_stream() parks frees credit and unblocks it.
        std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError> s2;
        auto do_open =
            [](InMemoryQuicConnection& c,
               std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>& out) -> coro::Task<void> {
            out = co_await c.open_stream(net::QuicStreamType::BIDI);
        };
        auto do_close_after_parked = [](InMemoryQuicConnection& c, net::QuicStream& st) -> coro::Task<void> {
            co_await c.wait_open_parked();
            st.close();
        };

        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(do_open(conn, s2));
            group.spawn(do_close_after_parked(conn, **s1));
            co_return;
        });

        EXPECT_TRUE(s2.has_value());
        if (s2) {
            EXPECT_NE((*s2)->id(), (*s1)->id());
        }
    }());
}

TEST(QuicStreamTest, AcceptStream_PolicyAndIncoming_EnforcesRejectWaitsAndCancels) {
    // 1. REJECT policy returns INCOMING_STREAMS_DISABLED immediately.
    {
        InMemoryQuicConnection conn(net::QuicOptions{.incoming_streams = net::QuicIncomingStreamPolicy::REJECT});
        coro::ManualClock clock;
        coro::Loop loop{clock};
        coro::run(loop, [&]() -> coro::Task<void> {
            EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
            const auto accepted = co_await conn.accept_stream();
            EXPECT_FALSE(accepted.has_value());
            EXPECT_EQ(accepted.error().code(), net::QuicStreamErrorCode::INCOMING_STREAMS_DISABLED);
        }());
    }

    // 2. ACCEPT policy waits for peer stream, supports cancel, and delivers incoming UNI.
    {
        InMemoryQuicConnection conn(net::QuicOptions{.incoming_streams = net::QuicIncomingStreamPolicy::ACCEPT});
        coro::ManualClock clock;
        coro::Loop loop{clock};
        coro::run(loop, [&]() -> coro::Task<void> {
            EXPECT_TRUE((co_await conn.ensure_connected()).has_value());

            const auto timed_out =
                co_await coro::with_timeout(std::chrono::milliseconds{10}, [&]() { return conn.accept_stream(); });
            EXPECT_TRUE(timed_out.timed_out);
            EXPECT_EQ(clock.now(), coro::TimePoint{std::chrono::milliseconds{10}});

            std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError> accepted;
            auto do_accept =
                [](InMemoryQuicConnection& c,
                   std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>& out) -> coro::Task<void> {
                out = co_await c.accept_stream();
            };
            auto do_push_after_parked = [](InMemoryQuicConnection& c) -> coro::Task<void> {
                co_await c.wait_accept_parked();
                auto* peer_uni = c.enqueue_incoming(net::QuicStreamType::UNI);
                const std::array<std::uint8_t, 3> msg{4, 5, 6};
                peer_uni->push_rx(msg);
                peer_uni->push_remote_fin();
            };

            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(do_accept(conn, accepted));
                group.spawn(do_push_after_parked(conn));
                co_return;
            });

            EXPECT_TRUE(accepted.has_value());
            if (!accepted) {
                co_return;
            }
            EXPECT_EQ((*accepted)->type(), net::QuicStreamType::UNI);
            // Peer UNI is read-only: send_some/finish fail with INVALID_STATE.
            const std::array<std::uint8_t, 1> one{1};
            EXPECT_EQ((co_await (*accepted)->send_some(one)).error().code(), net::QuicStreamErrorCode::INVALID_STATE);
            EXPECT_EQ((co_await (*accepted)->finish()).error().code(), net::QuicStreamErrorCode::INVALID_STATE);

            std::array<std::uint8_t, 3> rx{};
            EXPECT_TRUE((co_await (*accepted)->read_exact(rx)).has_value());
            EXPECT_EQ(rx, (std::array<std::uint8_t, 3>{4, 5, 6}));
        }());
    }
}

TEST(QuicStreamTest, ExchangeStream_ResponseLimit_EnforcesBoundAndReusesConnection) {
    InMemoryQuicConnection conn;
    conn.set_stream_chunks(/*read_chunk=*/4, /*write_chunk=*/4);
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());

        auto do_exchange = [](InMemoryQuicConnection& c, std::span<const std::uint8_t> request, std::size_t max_bytes,
                              std::expected<std::vector<std::uint8_t>, net::QuicStreamError>& out) -> coro::Task<void> {
            out = co_await c.exchange_stream(request, max_bytes);
        };
        auto do_reply = [](InMemoryQuicConnection& c, std::uint64_t sid, std::span<const std::uint8_t> expected_req,
                           std::span<const std::uint8_t> resp, bool check_req) -> coro::Task<void> {
            auto* raw = co_await c.wait_stream_opened(sid);
            EXPECT_NE(raw, nullptr);
            if (raw == nullptr) {
                co_return;
            }
            co_await raw->wait_local_fin();
            if (check_req) {
                EXPECT_EQ(raw->sent_bytes(), std::vector<std::uint8_t>(expected_req.begin(), expected_req.end()));
                EXPECT_TRUE(raw->saw_local_fin());
            }
            raw->push_rx(resp);
            raw->push_remote_fin();
        };

        // 1. Sequential reuse with exact-limit response succeeds.
        const std::vector<std::uint8_t> req{1, 2, 3, 4, 5};
        const std::vector<std::uint8_t> exact_resp{10, 20, 30, 40, 50, 60};
        std::expected<std::vector<std::uint8_t>, net::QuicStreamError> res1;
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(do_exchange(conn, req, exact_resp.size(), res1));
            group.spawn(do_reply(conn, 0U, req, exact_resp, /*check_req=*/true));
            co_return;
        });
        EXPECT_TRUE(res1.has_value());
        if (res1) {
            EXPECT_EQ(*res1, exact_resp);
        }

        // 2. Oversized response yields RESPONSE_TOO_LARGE with stream_id.
        const std::vector<std::uint8_t> big_resp(16U, std::uint8_t{0xAB});
        std::expected<std::vector<std::uint8_t>, net::QuicStreamError> res2;
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(do_exchange(conn, req, 10U, res2));
            group.spawn(do_reply(conn, 4U, req, big_resp, /*check_req=*/false));
            co_return;
        });
        EXPECT_FALSE(res2.has_value());
        if (!res2) {
            EXPECT_EQ(res2.error().code(), net::QuicStreamErrorCode::RESPONSE_TOO_LARGE);
            EXPECT_EQ(res2.error().stream_id(), 4U);
        }
        EXPECT_TRUE(conn.connected());
    }());
}

TEST(QuicStreamTest, ReadExactSendAllExchange_ZeroProgress_ReturnInvalidState) {
    class ZeroProgressStream final : public net::QuicStream {
    public:
        explicit ZeroProgressStream(const bool zero_read) : zero_read_(zero_read) {}

        coro::Task<std::expected<std::size_t, net::QuicStreamError>> read_some(std::span<std::uint8_t>) override {
            co_return std::size_t{0};
        }

        coro::Task<std::expected<std::size_t, net::QuicStreamError>> send_some(
            const std::span<const std::uint8_t> data) override {
            co_return zero_read_ ? data.size() : std::size_t{0};
        }

        coro::Task<std::expected<void, net::QuicStreamError>> finish() override { co_return {}; }

        coro::Task<std::expected<void, net::QuicStreamError>> reset(std::uint64_t) override { co_return {}; }

        void close() noexcept override { closed_ = true; }

        [[nodiscard]] std::uint64_t id() const noexcept override { return 12U; }

        [[nodiscard]] net::QuicStreamType type() const noexcept override { return net::QuicStreamType::BIDI; }

        [[nodiscard]] net::QuicStreamState state() const noexcept override {
            return closed_ ? net::QuicStreamState::CLOSED : net::QuicStreamState::OPEN;
        }

        [[nodiscard]] bool connected() const noexcept override { return !closed_; }

    private:
        bool zero_read_{true};
        bool closed_{false};
    };

    class ZeroProgressConn final : public net::QuicConnection {
    public:
        coro::Task<std::expected<void, net::IoError>> ensure_connected() override { co_return {}; }

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> open_stream(
            net::QuicStreamType) override {
            co_return std::make_unique<ZeroProgressStream>(true);
        }

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> accept_stream() override {
            co_return std::unexpected(net::QuicStreamError::incoming_streams_disabled());
        }

        void close() noexcept override {}

        [[nodiscard]] bool connected() const noexcept override { return true; }

        [[nodiscard]] std::string_view selected_alpn() const noexcept override { return "test"; }
    };

    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, []() -> coro::Task<void> {
        ZeroProgressStream read_zero(/*zero_read=*/true);
        std::array<std::uint8_t, 4> rbuf{};
        const auto re = co_await read_zero.read_exact(rbuf);
        EXPECT_FALSE(re.has_value());
        if (!re) {
            EXPECT_EQ(re.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
            EXPECT_EQ(re.error().stream_id(), 12U);
        }

        ZeroProgressStream write_zero(/*zero_read=*/false);
        const std::array<std::uint8_t, 4> wbuf{1, 2, 3, 4};
        const auto sa = co_await write_zero.send_all(wbuf);
        EXPECT_FALSE(sa.has_value());
        if (!sa) {
            EXPECT_EQ(sa.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
            EXPECT_EQ(sa.error().stream_id(), 12U);
        }

        ZeroProgressConn conn;
        const auto ex = co_await conn.exchange_stream(wbuf, 64U);
        EXPECT_FALSE(ex.has_value());
        if (!ex) {
            EXPECT_EQ(ex.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
            EXPECT_EQ(ex.error().stream_id(), 12U);
        }
    }());
}

TEST(QuicStreamTest, Reset_ContractValidation_RejectsOutOfRangePostFinishAndPeerUni) {
    InMemoryQuicConnection conn(net::QuicOptions{.incoming_streams = net::QuicIncomingStreamPolicy::ACCEPT});
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());

        // 1. Out-of-range error code (> 2^62 - 1) fails with INVALID_STATE and leaves stream open.
        auto bidi_exp = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(bidi_exp.has_value());
        auto& bidi = **bidi_exp;
        auto* raw_bidi = conn.find_stream(bidi.id());
        const auto bad_code = co_await bidi.reset(net::MAX_QUIC_APP_ERROR_CODE + 1U);
        EXPECT_FALSE(bad_code.has_value());
        if (!bad_code) {
            EXPECT_EQ(bad_code.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
            EXPECT_EQ(bad_code.error().stream_id(), bidi.id());
        }
        EXPECT_EQ(bidi.state(), net::QuicStreamState::OPEN);

        // 2. Post-finish reset fails with INVALID_STATE while receive side remains usable.
        EXPECT_TRUE((co_await bidi.finish()).has_value());
        const auto post_fin = co_await bidi.reset(0x42U);
        EXPECT_FALSE(post_fin.has_value());
        if (!post_fin) {
            EXPECT_EQ(post_fin.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
            EXPECT_EQ(post_fin.error().stream_id(), bidi.id());
        }
        EXPECT_EQ(bidi.state(), net::QuicStreamState::HALF_CLOSED_LOCAL);
        const std::array<std::uint8_t, 2> reply{11, 22};
        raw_bidi->push_rx(reply);
        raw_bidi->push_remote_fin();
        std::array<std::uint8_t, 2> rx{};
        EXPECT_TRUE((co_await bidi.read_exact(rx)).has_value());
        EXPECT_EQ(rx, reply);

        // 3. Peer-initiated UNI stream cannot send RESET_STREAM -> INVALID_STATE.
        auto* raw_uni = conn.enqueue_incoming(net::QuicStreamType::UNI);
        auto uni_exp = co_await conn.accept_stream();
        EXPECT_TRUE(uni_exp.has_value());
        auto& peer_uni = **uni_exp;
        const auto uni_reset = co_await peer_uni.reset(0x55U);
        EXPECT_FALSE(uni_reset.has_value());
        if (!uni_reset) {
            EXPECT_EQ(uni_reset.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
            EXPECT_EQ(uni_reset.error().stream_id(), peer_uni.id());
        }
        raw_uni->push_rx(reply);
        raw_uni->push_remote_fin();
        EXPECT_TRUE((co_await peer_uni.read_exact(rx)).has_value());
        EXPECT_EQ(rx, reply);
    }());
}

TEST(QuicStreamTest, ExchangeStream_CancellationAtSendFinishRead_ClosesStreamAndKeepsConnectionHealthy) {
    InMemoryQuicConnection conn;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        const std::vector<std::uint8_t> req{1, 2, 3, 4};

        // 1. Cancel during send_all().
        {
            coro::CancelScope* exchange_scope = nullptr;
            bool cancelled = false;
            auto run_exchange = [&]() -> coro::Task<void> {
                const auto outcome = co_await coro::with_cancel_scope(
                    [&](coro::CancelScope& scope)
                        -> coro::Task<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>> {
                        exchange_scope = &scope;
                        co_return co_await conn.exchange_stream(req, 64U);
                    });
                cancelled = outcome.cancelled;
            };
            auto block_and_cancel = [&]() -> coro::Task<void> {
                auto* raw = co_await conn.wait_stream_opened(0U);
                raw->set_tx_blocked(true);
                co_await raw->wait_write_parked();
                exchange_scope->cancel();
            };
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_exchange());
                group.spawn(block_and_cancel());
                co_return;
            });
            EXPECT_TRUE(cancelled);
            EXPECT_EQ(conn.find_stream(0U), nullptr);
            EXPECT_TRUE(conn.connected());
        }

        // 2. Cancel during finish().
        {
            coro::CancelScope* exchange_scope = nullptr;
            bool cancelled = false;
            auto run_exchange = [&]() -> coro::Task<void> {
                const auto outcome = co_await coro::with_cancel_scope(
                    [&](coro::CancelScope& scope)
                        -> coro::Task<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>> {
                        exchange_scope = &scope;
                        co_return co_await conn.exchange_stream(req, 64U);
                    });
                cancelled = outcome.cancelled;
            };
            auto block_and_cancel = [&]() -> coro::Task<void> {
                auto* raw = co_await conn.wait_stream_opened(4U);
                raw->set_finish_blocked(true);
                co_await raw->wait_finish_parked();
                exchange_scope->cancel();
            };
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_exchange());
                group.spawn(block_and_cancel());
                co_return;
            });
            EXPECT_TRUE(cancelled);
            EXPECT_EQ(conn.find_stream(4U), nullptr);
            EXPECT_TRUE(conn.connected());
        }

        // 3. Cancel during read_some().
        {
            coro::CancelScope* exchange_scope = nullptr;
            bool cancelled = false;
            auto run_exchange = [&]() -> coro::Task<void> {
                const auto outcome = co_await coro::with_cancel_scope(
                    [&](coro::CancelScope& scope)
                        -> coro::Task<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>> {
                        exchange_scope = &scope;
                        co_return co_await conn.exchange_stream(req, 64U);
                    });
                cancelled = outcome.cancelled;
            };
            auto cancel_on_read = [&]() -> coro::Task<void> {
                auto* raw = co_await conn.wait_stream_opened(8U);
                co_await raw->wait_read_parked();
                exchange_scope->cancel();
            };
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_exchange());
                group.spawn(cancel_on_read());
                co_return;
            });
            EXPECT_TRUE(cancelled);
            EXPECT_EQ(conn.find_stream(8U), nullptr);
            EXPECT_TRUE(conn.connected());
        }
    }());
}

TEST(QuicStreamTest, Destructor_WithPendingRead_Terminates) {
    EXPECT_DEATH(
        {
            InMemoryQuicConnection conn;
            coro::ManualClock clock;
            coro::Loop loop{clock};
            coro::run(loop, [&]() -> coro::Task<void> {
                [[maybe_unused]] const auto connected = co_await conn.ensure_connected();
                auto stream = std::move(*co_await conn.open_stream(net::QuicStreamType::BIDI));
                auto* raw = conn.find_stream(stream->id());
                std::array<std::uint8_t, 4> buf{};
                auto do_read = [](net::QuicStream& st, std::span<std::uint8_t> b) -> coro::Task<void> {
                    [[maybe_unused]] const auto r = co_await st.read_some(b);
                };
                auto destroy_while_parked = [](std::unique_ptr<net::QuicStream>& owner,
                                               InMemoryQuicStream* r) -> coro::Task<void> {
                    co_await r->wait_read_parked();
                    owner.reset();
                };
                co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                    group.spawn(do_read(*stream, buf));
                    group.spawn(destroy_while_parked(stream, raw));
                    co_return;
                });
            }());
        },
        "");
}

}  // namespace
