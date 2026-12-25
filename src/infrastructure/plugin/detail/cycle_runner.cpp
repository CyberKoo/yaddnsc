#include "cycle_runner.h"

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

namespace plugin {

struct CycleRunner::Control {
    explicit Control(std::unique_ptr<DriverSession> driver_session) : session(std::move(driver_session)) {}

    std::unique_ptr<DriverSession> session;
    coro::Notification owner_changed;
    coro::Notification result_ready;
    std::optional<DriverSessionResult> result;
    std::exception_ptr error;
    bool subscriber_active{false};
    bool error_observed{false};
    bool plugin_cancelled{false};
    bool session_done{false};
    bool cancel_delivered{false};
    bool consumed{false};

    void request_cancel() noexcept {
        if (!cancel_delivered && !session_done && session != nullptr) {
            cancel_delivered = true;
            session->request_cancel();
        }
        owner_changed.notify();
    }

    void record_error(std::exception_ptr defect) noexcept {
        if (!error) {
            error = std::move(defect);
        }
    }

    static void request_cancel_hook(void* context) noexcept { static_cast<Control*>(context)->request_cancel(); }

    static coro::Task<void> drive_cycle(std::shared_ptr<Control> state) {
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

        state->session_done = true;
        state->result_ready.notify();
        while (state->subscriber_active) {
            co_await state->owner_changed.wait();
        }
    }

    static coro::Task<void> own_cycle(std::shared_ptr<Control> state) {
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

    static void start_cycle(const coro::NurseryToken& nursery, const std::shared_ptr<Control>& state) {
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
};

CycleRunner::CycleRunner(coro::CancelScope& caller_scope, std::unique_ptr<DriverSession> session,
                         const coro::NurseryToken nursery)
    : control_(std::make_shared<Control>(std::move(session))), caller_scope_(caller_scope),
      cancellation_(caller_scope, control_.get(), &Control::request_cancel_hook) {
    control_->subscriber_active = true;
    try {
        Control::start_cycle(nursery, control_);
    } catch (...) {
        cancellation_.disarm();
        control_->subscriber_active = false;
        throw;
    }
}

CycleRunner::~CycleRunner() noexcept {
    cancellation_.disarm();
    if (control_) {
        control_->subscriber_active = false;
        control_->owner_changed.notify();
    }
}

coro::Notification::Waiter CycleRunner::wait_ready() noexcept {
    return control_->result_ready.wait();
}

DriverSessionOutcome CycleRunner::take_result() {
    caller_scope_.throw_if_cancelled();
    if (control_->consumed) {
        throw std::logic_error("driver cycle result already consumed");
    }
    control_->consumed = true;
    if (control_->error) {
        control_->error_observed = true;
        std::rethrow_exception(control_->error);
    }
    if (control_->plugin_cancelled) {
        caller_scope_.throw_if_cancelled();
        return DriverSessionOutcome{{}, true};
    }
    if (!control_->result.has_value()) {
        throw std::logic_error("driver cycle published without a result");
    }
    auto result = std::move(*control_->result);
    control_->result.reset();
    return DriverSessionOutcome{std::move(result), false};
}

}  // namespace plugin
