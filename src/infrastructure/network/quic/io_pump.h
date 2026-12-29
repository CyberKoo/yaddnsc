//
// net — leader/follower UDP+timer coroutine I/O pump for QUIC connections.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_IO_PUMP_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_IO_PUMP_H

#include <cstdint>
#include <expected>
#include <vector>

#include "coro/notification.hpp"
#include "coro/task.hpp"
#include "infrastructure/network/transport/io_error.h"

#include "config_cmake.h"

struct ssl_st;

namespace coro {
class CancelScope;
}  // namespace coro

namespace net::quic {

#if YADDNSC_HAS_QUIC

/// Coordinates a single UDP+timer poll leader and parked follower streams for
/// one multiplexed QUIC connection. Loop-thread only.
class IoPump {
public:
    using UsableFn = bool (*)(const void* context) noexcept;

    IoPump() = default;

    IoPump(const IoPump&) = delete;
    IoPump& operator=(const IoPump&) = delete;

    /// Wait for socket readiness or QUIC timer expiry (as leader) or for the
    /// active leader to finish driving events (as follower).
    [[nodiscard]] coro::Task<std::expected<void, IoError>> wait(ssl_st* conn, int fd, UsableFn is_usable,
                                                                const void* context);

    /// Wake all parked follower streams and cancel the active leader's local
    /// poll scope so every stream retries its SSL_* call.
    void wake_all() noexcept;

    /// Clear leader state on connection teardown and wake all waiters.
    void reset() noexcept;

private:
    /// Notify all parked follower streams without cancelling the pump scope.
    void notify_waiters() noexcept;

    [[nodiscard]] coro::Task<std::expected<void, IoError>> pump_once(ssl_st* conn, int fd, std::uint64_t start_gen,
                                                                     UsableFn is_usable, const void* context);

    bool active_{false};
    bool leader_want_write_{false};
    std::uint64_t generation_{0};
    coro::CancelScope* pump_scope_{nullptr};
    std::vector<coro::Notification*> waiters_;
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace net::quic

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_IO_PUMP_H
