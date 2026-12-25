// Coroutine runtime — internal notification state.
//
// Kept as a leaf detail header so the waiter (detail/notification_wait.hpp) never
// includes the public notification.hpp: the same acyclic-include rule as
// detail/mutex_state.hpp.
#ifndef YADDNSC_CORO_DETAIL_NOTIFICATION_STATE_HPP
#define YADDNSC_CORO_DETAIL_NOTIFICATION_STATE_HPP

#include <cassert>

#include "coro/detail/wait_operation.hpp"

namespace coro::detail {

/// Encapsulated state shared between a Notification and its single live wait.
class NotificationState {
public:
    NotificationState() noexcept = default;

    NotificationState(const NotificationState&) = delete;
    NotificationState& operator=(const NotificationState&) = delete;
    NotificationState(NotificationState&&) = delete;
    NotificationState& operator=(NotificationState&&) = delete;

    [[nodiscard]] bool has_waiter() const noexcept { return waiter_ != nullptr; }

    void notify() noexcept {
        pending_ = true;
        if (waiter_ != nullptr) {
            waiter_->event_ready();
        }
    }

    [[nodiscard]] bool try_consume_pending() noexcept {
        if (!pending_) {
            return false;
        }
        pending_ = false;
        return true;
    }

    void attach_waiter(WaitOperation& waiter) noexcept {
        assert(waiter_ == nullptr && "notification already has an active waiter");
        waiter_ = &waiter;
    }

    void detach_waiter() noexcept { waiter_ = nullptr; }

    void clear_pending() noexcept { pending_ = false; }

private:
    bool pending_ = false;
    WaitOperation* waiter_ = nullptr;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_NOTIFICATION_STATE_HPP
