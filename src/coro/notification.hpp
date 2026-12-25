//
// Coroutine runtime — Notification.
//
// A single-waiter, coalescing state-change notification. Loop thread only.
//

#ifndef YADDNSC_CORO_NOTIFICATION_HPP
#define YADDNSC_CORO_NOTIFICATION_HPP

#include <cassert>
#include <exception>

#include "coro/detail/notification_state.hpp"
#include "coro/detail/notification_wait.hpp"  // IWYU pragma: export

namespace coro {

/// A single-waiter, coalescing state-change notification.
///
/// Lifetime: a Notification must outlive every wait on it. Destruction with a
/// live wait terminates in production (assert in Debug).
class Notification {
public:
    using Waiter = detail::NotificationWaitable;

    Notification() = default;

    ~Notification() noexcept {
        assert(!state_.has_waiter() && "notification destroyed with a live wait");
        if (state_.has_waiter()) {
            std::terminate();
        }
    }

    Notification(const Notification&) = delete;
    Notification& operator=(const Notification&) = delete;
    Notification(Notification&&) = delete;
    Notification& operator=(Notification&&) = delete;

    /// Deliver a notification to the live waiter or retain one pending signal.
    void notify() noexcept { state_.notify(); }

    /// Wait for the next notification.
    [[nodiscard]] detail::NotificationWaitable wait() noexcept { return detail::NotificationWaitable{state_}; }

private:
    detail::NotificationState state_;
};

}  // namespace coro

#endif  // YADDNSC_CORO_NOTIFICATION_HPP
