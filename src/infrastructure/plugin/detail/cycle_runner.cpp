#include "cycle_runner.h"

#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>
#include <variant>

#include "coro/cancel_scope.h"
#include "coro/cancelled.h"
#include "coro/notification.hpp"
#include "coro/nursery.hpp"
#include "coro/scope.hpp"

namespace plugin {

struct CycleRunner::Control {
    enum class Phase { RUNNING, CANCELLING, PUBLISHED, DONE };
    enum class Subscriber { ACTIVE, CONSUMED, DETACHED };

    struct PluginCancelled {};

    using Outcome = std::variant<std::monostate, DriverSessionResult, PluginCancelled, std::exception_ptr>;

    explicit Control(std::unique_ptr<DriverSession> driver_session) : session(std::move(driver_session)) {}

    std::unique_ptr<DriverSession> session;
    coro::Notification owner_changed;
    coro::Notification result_ready;
    Outcome outcome{std::monostate{}};
    Phase phase{Phase::RUNNING};
    Subscriber subscriber{Subscriber::ACTIVE};

    void request_cancel() noexcept {
        if (phase == Phase::RUNNING && session != nullptr) {
            phase = Phase::CANCELLING;
            session->request_cancel();
        }
    }

    void detach_subscriber() noexcept {
        if (subscriber == Subscriber::ACTIVE) {
            subscriber = Subscriber::DETACHED;
            owner_changed.notify();
        }
    }

    void publish_result(DriverSessionOutcome session_outcome) {
        if (session_outcome.plugin_cancelled) {
            outcome.emplace<PluginCancelled>();
        } else {
            outcome.emplace<DriverSessionResult>(std::move(session_outcome.result));
        }
        phase = Phase::PUBLISHED;
        result_ready.notify();
    }

    void publish_cancelled() noexcept {
        if (std::holds_alternative<std::monostate>(outcome)) {
            outcome.emplace<PluginCancelled>();
        }
        request_cancel();
        phase = Phase::PUBLISHED;
        result_ready.notify();
    }

    void publish_error(const std::exception_ptr& defect) noexcept {
        if (!std::holds_alternative<std::exception_ptr>(outcome)) {
            outcome.emplace<std::exception_ptr>(defect);
        }
        phase = Phase::PUBLISHED;
        result_ready.notify();
    }

    static void request_cancel_hook(void* context) noexcept { static_cast<Control*>(context)->request_cancel(); }

    static coro::Task<void> drive_cycle(std::shared_ptr<Control> state) {
        try {
            auto session_outcome = co_await state->session->run();
            state->publish_result(std::move(session_outcome));
        } catch (const coro::Cancelled&) {
            state->publish_cancelled();
        } catch (...) {
            state->publish_error(std::current_exception());
        }

        while (state->subscriber == Subscriber::ACTIVE) {
            co_await state->owner_changed.wait();
        }
    }

    static coro::Task<void> own_cycle(std::shared_ptr<Control> state) {
        auto& parent = co_await coro::current_scope();
        const coro::CancelObserver cancellation{parent, state.get(), &request_cancel_hook};
        try {
            co_await coro::non_cancellable([&state](coro::CancelScope&) { return drive_cycle(state); });
        } catch (const coro::Cancelled&) {
            state->publish_cancelled();
        } catch (...) {
            state->publish_error(std::current_exception());
        }
        state->phase = Phase::DONE;
        if (const auto* defect = std::get_if<std::exception_ptr>(&state->outcome);
            defect != nullptr && state->subscriber != Subscriber::CONSUMED) {
            std::rethrow_exception(*defect);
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
            state->publish_error(std::current_exception());
            throw;
        }
    }
};

CycleRunner::CycleRunner(coro::CancelScope& caller_scope, std::unique_ptr<DriverSession> session,
                         const coro::NurseryToken& nursery)
    : control_(std::make_shared<Control>(std::move(session))), caller_scope_(caller_scope),
      cancellation_(caller_scope, control_.get(), &Control::request_cancel_hook) {
    try {
        Control::start_cycle(nursery, control_);
    } catch (...) {
        cancellation_.disarm();
        control_->detach_subscriber();
        throw;
    }
}

CycleRunner::~CycleRunner() noexcept {
    cancellation_.disarm();
    if (control_) {
        control_->detach_subscriber();
    }
}

coro::Notification::Waiter CycleRunner::wait_ready() noexcept {
    return control_->result_ready.wait();
}

DriverSessionOutcome CycleRunner::take_result() {
    caller_scope_.throw_if_cancelled();
    if (control_->subscriber == Control::Subscriber::CONSUMED) {
        throw std::logic_error("driver cycle result already consumed");
    }
    if (control_->phase != Control::Phase::PUBLISHED) {
        throw std::logic_error("driver cycle published without a result");
    }
    control_->subscriber = Control::Subscriber::CONSUMED;
    control_->owner_changed.notify();

    if (const auto* defect = std::get_if<std::exception_ptr>(&control_->outcome)) {
        std::rethrow_exception(*defect);
    }
    if (std::holds_alternative<Control::PluginCancelled>(control_->outcome)) {
        caller_scope_.throw_if_cancelled();
        return DriverSessionOutcome{{}, true};
    }
    if (auto* result = std::get_if<DriverSessionResult>(&control_->outcome)) {
        auto taken = std::move(*result);
        control_->outcome.emplace<std::monostate>();
        return DriverSessionOutcome{std::move(taken), false};
    }
    throw std::logic_error("driver cycle published without a result");
}

}  // namespace plugin
