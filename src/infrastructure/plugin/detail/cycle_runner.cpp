#include "cycle_runner.h"

#include <atomic>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#include "coro/cancel_scope.h"
#include "coro/cancelled.h"
#include "coro/notification.hpp"
#include "coro/nursery.hpp"
#include "coro/scope.hpp"
#include "coro/with_nursery.hpp"

namespace plugin {
namespace {

struct CycleControl {
    explicit CycleControl(std::unique_ptr<DriverSession> driver_session) : session(std::move(driver_session)) {}

    std::unique_ptr<DriverSession> session;
    std::atomic<bool> cancelled{false};
    coro::Notification owner_changed;
    coro::Notification cancel_changed;
    coro::Notification result_ready;
    std::optional<DriverSessionResult> result;
    std::exception_ptr error;
    bool subscriber_active{false};
    bool error_observed{false};
    bool plugin_cancelled{false};
    bool session_done{false};
    bool consumed{false};

    void request_cancel() noexcept {
        cancelled.store(true, std::memory_order_release);
        owner_changed.notify();
        cancel_changed.notify();
    }

    void record_error(std::exception_ptr defect) noexcept {
        if (!error) {
            error = std::move(defect);
        }
    }
};

using Control = std::shared_ptr<CycleControl>;

void request_cancel_hook(void* context) noexcept {
    static_cast<CycleControl*>(context)->request_cancel();
}

coro::Task<void> watch_cancellation(Control state) {
    while (!state->session_done) {
        if (state->cancelled.load(std::memory_order_acquire)) {
            state->session->request_cancel();
            co_return;
        }
        co_await state->cancel_changed.wait();
    }
}

struct SessionDoneGuard {
    Control state;

    ~SessionDoneGuard() noexcept {
        state->session_done = true;
        state->cancel_changed.notify();
    }
};

coro::Task<void> run_protocol(Control state) {
    co_await coro::with_nursery(
        [&state](coro::Nursery& watcher_group) -> coro::Task<void> {
            const SessionDoneGuard done_guard{state};
            watcher_group.spawn_discard(watch_cancellation(state));

            try {
                auto outcome = co_await state->session->run();
                state->plugin_cancelled = outcome.plugin_cancelled;
                state->result.emplace(std::move(outcome.result));
            } catch (const coro::Cancelled&) {
                state->plugin_cancelled = true;
                state->request_cancel();
            } catch (...) {
                state->record_error(std::current_exception());
            }
        },
        coro::NurseryPolicy::SUPERVISOR);
}

coro::Task<void> drive_cycle(Control state) {
    try {
        co_await run_protocol(state);
    } catch (const coro::Cancelled&) {
        state->plugin_cancelled = true;
        state->request_cancel();
    } catch (...) {
        state->record_error(std::current_exception());
    }

    state->result_ready.notify();
    while (state->subscriber_active) {
        co_await state->owner_changed.wait();
    }
}

coro::Task<void> own_cycle(Control state) {
    auto& parent = co_await coro::current_scope();
    const coro::CancelObserver cancellation{parent, state.get(), &request_cancel_hook};
    try {
        co_await coro::non_cancellable([state](coro::CancelScope&) mutable { return drive_cycle(state); });
    } catch (const coro::Cancelled&) {
        state->plugin_cancelled = true;
        state->request_cancel();
    } catch (...) {
        state->record_error(std::current_exception());
    }
    if (state->error && !state->error_observed) {
        std::rethrow_exception(state->error);
    }
}

class CycleSubscription {
public:
    CycleSubscription(Control state, coro::CancelScope& scope) noexcept
        : state_(std::move(state)), scope_(scope), cancellation_(scope, state_.get(), &request_cancel_hook) {
        state_->subscriber_active = true;
    }

    ~CycleSubscription() noexcept {
        state_->subscriber_active = false;
        state_->owner_changed.notify();
    }

    CycleSubscription(const CycleSubscription&) = delete;
    CycleSubscription& operator=(const CycleSubscription&) = delete;

    [[nodiscard]] DriverSessionOutcome take_result() {
        scope_.throw_if_cancelled();
        if (state_->consumed) {
            throw std::logic_error("driver cycle result already consumed");
        }
        state_->consumed = true;
        if (state_->error) {
            state_->error_observed = true;
            std::rethrow_exception(state_->error);
        }
        if (state_->plugin_cancelled) {
            scope_.throw_if_cancelled();
            return DriverSessionOutcome{{}, true};
        }
        if (!state_->result.has_value()) {
            throw std::logic_error("driver cycle published without a result");
        }
        auto result = std::move(*state_->result);
        state_->result.reset();
        return DriverSessionOutcome{std::move(result), false};
    }

private:
    Control state_;
    coro::CancelScope& scope_;
    coro::CancelObserver cancellation_;
};

void start_cycle(const coro::NurseryToken& nursery, const Control& state) {
    auto* group = nursery.get();
    if (group == nullptr) {
        throw std::logic_error("plugin cycle requires a live root nursery");
    }
    try {
        group->spawn_discard(own_cycle(state));
    } catch (...) {
        state->record_error(std::current_exception());
        state->result_ready.notify();
        throw;
    }
}

}  // namespace

struct CycleRunner::Impl {
    Control state;
    std::unique_ptr<CycleSubscription> subscription;
};

CycleRunner::CycleRunner(coro::CancelScope& caller_scope, std::unique_ptr<DriverSession> session,
                         coro::NurseryToken nursery)
    : impl_(std::make_unique<Impl>()) {
    caller_scope.throw_if_cancelled();
    impl_->state = std::make_shared<CycleControl>(std::move(session));
    impl_->subscription = std::make_unique<CycleSubscription>(impl_->state, caller_scope);
    start_cycle(nursery, impl_->state);
}

CycleRunner::~CycleRunner() = default;

coro::Notification::Waiter CycleRunner::wait_ready() noexcept {
    return impl_->state->result_ready.wait();
}

DriverSessionOutcome CycleRunner::take_result() {
    return impl_->subscription->take_result();
}

}  // namespace plugin
