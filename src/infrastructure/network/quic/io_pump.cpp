//
// net — leader/follower UDP+timer coroutine I/O pump implementation.
//

#include "io_pump.h"

#include <cassert>
#include <chrono>
#include <system_error>
#include <utility>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>
#include <sys/time.h>

#include "coro/cancelled.h"
#include "coro/fd_wait.hpp"
#include "coro/scope.hpp"
#include "coro/sleep.hpp"
#include "coro/time.h"
#include "infrastructure/logging/level_enabled.h"

namespace net::quic {
namespace {

[[nodiscard]] coro::Task<std::error_code> wait_fd_direction(const int fd, const bool want_read, const bool want_write) {
    if (want_read && want_write) {
        co_return co_await coro::wait_read_or_write(fd);
    }
    if (want_write) {
        co_return co_await coro::wait_writable(fd);
    }
    co_return co_await coro::wait_readable(fd);
}

}  // namespace

void IoPump::notify_waiters() noexcept {
    auto waiters = std::move(waiters_);
    waiters_.clear();
    for (coro::Notification* waiter : waiters) {
        waiter->notify();
    }
}

void IoPump::wake_all() noexcept {
    ++generation_;
    notify_waiters();
    if (pump_scope_ != nullptr) {
        pump_scope_->cancel();
    }
}

void IoPump::reset() noexcept {
    active_ = false;
    leader_want_write_ = false;
    wake_all();
}

coro::Task<std::expected<void, IoError>> IoPump::pump_once(ssl_st* conn, const int fd, const std::uint64_t start_gen,
                                                           const UsableFn is_usable, const void* context) {
    assert(conn != nullptr && fd >= 0);
    const bool want_write = SSL_net_write_desired(conn) != 0;
    const bool want_read = SSL_net_read_desired(conn) != 0;
    leader_want_write_ = want_write;
    timeval tv{};
    int is_infinite = 0;
    if (SSL_get_event_timeout(conn, &tv, &is_infinite) != 1) {
        ERR_clear_error();
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }

    struct ScopeGuard {
        IoPump& self;

        ScopeGuard(IoPump& pump, coro::CancelScope& scope) noexcept : self(pump) { self.pump_scope_ = &scope; }

        ScopeGuard(const ScopeGuard&) = delete;
        ScopeGuard& operator=(const ScopeGuard&) = delete;

        ~ScopeGuard() noexcept { self.pump_scope_ = nullptr; }
    };

    bool woke_before_arm = false;
    const auto scoped = co_await coro::with_cancel_scope(
        [this, fd, want_write, want_read, tv, is_infinite, start_gen,
         &woke_before_arm](coro::CancelScope& scope) -> coro::Task<std::expected<void, IoError>> {
            const ScopeGuard scope_guard{*this, scope};
            // A sibling's drive_events() can run while with_cancel_scope is
            // entering its child scope, before pump_scope_ is published. In
            // that case SSL_handle_events() may already have drained the socket
            // for this stream, so return immediately and re-try the SSL call.
            if (generation_ != start_gen) {
                woke_before_arm = true;
                co_return std::expected<void, IoError>{};
            }
            if (is_infinite == 0) {
                const auto timeout = std::chrono::seconds{tv.tv_sec} + std::chrono::microseconds{tv.tv_usec};
                if (timeout <= std::chrono::microseconds::zero()) {
                    co_await coro::sleep_for(coro::Duration::zero());
                    co_return std::expected<void, IoError>{};
                }
                if (want_write || want_read) {
                    const auto outcome = co_await coro::with_timeout(timeout, [fd, want_read, want_write]() {
                        return wait_fd_direction(fd, want_read, want_write);
                    });
                    if (!outcome.timed_out && *outcome) {
                        if (logging::level_enabled(spdlog::level::trace)) {
                            SPDLOG_TRACE("QUIC fd wait failed: {}", outcome->message());
                        }
                        co_return std::unexpected(IoError::CONNECTION_FAILED);
                    }
                    co_return std::expected<void, IoError>{};
                }
                co_await coro::sleep_for(timeout);
                co_return std::expected<void, IoError>{};
            }

            if (want_write || want_read) {
                const std::error_code wait = co_await wait_fd_direction(fd, want_read, want_write);
                if (wait) {
                    if (logging::level_enabled(spdlog::level::trace)) {
                        SPDLOG_TRACE("QUIC fd wait failed: {}", wait.message());
                    }
                    co_return std::unexpected(IoError::CONNECTION_FAILED);
                }
                co_return std::expected<void, IoError>{};
            }

            co_return std::unexpected(IoError::CONNECTION_FAILED);
        });

    if (scoped.cancelled || woke_before_arm) {
        co_return std::expected<void, IoError>{};
    }
    if (!*scoped) {
        co_return std::unexpected(scoped->error());
    }
    if (!is_usable(context)) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    SSL_handle_events(conn);
    co_return std::expected<void, IoError>{};
}

coro::Task<std::expected<void, IoError>> IoPump::wait(ssl_st* conn, const int fd, const UsableFn is_usable,
                                                      const void* context) {
    if (!is_usable(context)) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (!active_) {
        struct ActiveGuard {
            IoPump& self;

            explicit ActiveGuard(IoPump& pump) noexcept : self(pump) { self.active_ = true; }

            ActiveGuard(const ActiveGuard&) = delete;
            ActiveGuard& operator=(const ActiveGuard&) = delete;

            ~ActiveGuard() noexcept {
                self.pump_scope_ = nullptr;
                self.active_ = false;
                self.leader_want_write_ = false;
                self.notify_waiters();
            }
        };

        const std::uint64_t start_gen = generation_;
        const ActiveGuard guard{*this};
        auto pumped = co_await pump_once(conn, fd, start_gen, is_usable, context);
        if (!pumped) {
            co_return std::unexpected(pumped.error());
        }
        if (!is_usable(context)) {
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
        co_return {};
    }

    if (!leader_want_write_ && SSL_net_write_desired(conn) != 0) {
        // Cancel the current read-only leader round so the next turn flushes
        // queued QUIC frames (STREAM / *_BLOCKED) without waiting for peer input.
        leader_want_write_ = true;
        wake_all();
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
    if (!is_usable(context)) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    co_return {};
}

}  // namespace net::quic
