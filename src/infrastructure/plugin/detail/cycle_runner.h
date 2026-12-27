#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_CYCLE_RUNNER_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_CYCLE_RUNNER_H

#include <memory>

#include "coro/host.h"
#include "coro/notification.hpp"
#include "infrastructure/plugin/detail/driver_session.h"

namespace coro {
class CancelScope;
}

namespace plugin {

/// Owns the delivery lifecycle of one driver session. Construct directly in
/// the caller's coroutine frame so result consumption preserves the caller's
/// cancellation and scheduling semantics without an additional Task layer.
class CycleRunner {
public:
    CycleRunner(coro::CancelScope& caller_scope, std::unique_ptr<DriverSession> session,
                const coro::NurseryToken& nursery);
    ~CycleRunner() noexcept;

    CycleRunner(const CycleRunner&) = delete;
    CycleRunner& operator=(const CycleRunner&) = delete;
    CycleRunner(CycleRunner&&) = delete;
    CycleRunner& operator=(CycleRunner&&) = delete;

    /// One live wait for result publication. Await as
    /// `co_await runner.wait_ready()` inside the caller's frame.
    [[nodiscard]] coro::Notification::Waiter wait_ready() noexcept;

    /// Consume the completed session outcome exactly once. Rethrows any
    /// captured host defect or caller cancellation.
    [[nodiscard]] DriverSessionOutcome take_result();

private:
    struct Control;

    std::shared_ptr<Control> control_;
    coro::CancelScope& caller_scope_;
    coro::CancelObserver cancellation_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_CYCLE_RUNNER_H
