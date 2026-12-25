// Coroutine runtime — the awaitable behind Notification::wait().
#ifndef YADDNSC_CORO_DETAIL_NOTIFICATION_WAIT_HPP
#define YADDNSC_CORO_DETAIL_NOTIFICATION_WAIT_HPP

#include <coroutine>
#include <stdexcept>

#include "coro/cancel_scope.h"
#include "coro/detail/execution_record.hpp"
#include "coro/detail/notification_state.hpp"
#include "coro/detail/promise_base.h"
#include "coro/detail/wait_operation.hpp"

namespace coro::detail {

/// Awaits one notification round on a Notification.
class NotificationWaiter {
public:
    NotificationWaiter(const NotificationWaiter&) = delete;
    NotificationWaiter& operator=(const NotificationWaiter&) = delete;
    NotificationWaiter(NotificationWaiter&&) = delete;
    NotificationWaiter& operator=(NotificationWaiter&&) = delete;

    bool await_ready() const {
        if (state_->has_waiter()) {
            throw std::logic_error("coro::Notification supports a single live wait");
        }
        return false;
    }

    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        ExecutionRecord& record = require_execution(handle.promise());
        scope_ = record.scope();
        if (scope_ != nullptr && scope_->cancelled()) {
            return false;
        }
        if (state_->try_consume_pending()) {
            return false;
        }
        wait_.begin(record);
        if (scope_ != nullptr) {
            wait_.subscribe_cancel(*scope_, this, &NotificationWaiter::on_cancel);
        }
        state_->attach_waiter(wait_);
        wait_.commit_suspend();
        return true;
    }

    void await_resume() {
        if (wait_.started()) {
            wait_.begin_resume();
            wait_.finish();
        }
        state_->detach_waiter();
        if (scope_ != nullptr) {
            scope_->throw_if_cancelled();
        }
        state_->clear_pending();
    }

private:
    friend class NotificationWaitable;

    explicit NotificationWaiter(NotificationState& state) noexcept : state_(&state) {}

    static CancelAction on_cancel(void* context) noexcept {
        static_cast<void>(context);
        return CancelAction::RESUME;
    }

    NotificationState* state_;
    CancelScope* scope_ = nullptr;
    WaitOperation wait_{};
};

/// Reusable wait operation; each await owns an independent registration.
class NotificationWaitable {
public:
    explicit NotificationWaitable(NotificationState& state) noexcept : state_(&state) {}

    [[nodiscard]] NotificationWaiter operator co_await() const noexcept { return NotificationWaiter{*state_}; }

private:
    NotificationState* state_;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_NOTIFICATION_WAIT_HPP
