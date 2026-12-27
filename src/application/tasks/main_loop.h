#ifndef YADDNSC_APPLICATION_TASKS_MAIN_LOOP_H
#define YADDNSC_APPLICATION_TASKS_MAIN_LOOP_H

#include "coro/task.hpp"

namespace domain {
struct RuntimeConfig;
}

namespace app {
class DriverValidationPort;
struct Services;
class StopSignalPort;

/// How the run ended. The process exit status is the command handler's to
/// choose — the loop reports which of these happened, not how the OS should
/// treat it.
enum class MainLoopOutcome {
    /// A stop request ended the run: the work drained cleanly.
    GRACEFUL_SHUTDOWN,
    /// Startup validation rejected the configuration, so nothing was
    /// published against it.
    CONFIGURATION_REJECTED,
    /// Every subdomain task retired without a stop request.
    UPDATE_TASKS_ENDED,
};

/// Validate driver parameters, then run one task per subdomain.
/// A stop request cancels the work scope; the process adapter handles repeated
/// Ctrl-C throughout startup, execution and drain. Already-latched requests
/// prevent work from starting. Ordinary per-subdomain cycle defects are
/// isolated and retried inside `subdomain_task`; fatal faults that escape a
/// subdomain task (such as `std::bad_alloc`) and stop-watcher defects cancel
/// the run fail-fast and propagate.
/// Caller-owned ports (including the driver gateway and its host nursery) must
/// outlive this coroutine. Returns the named outcome; ancestor cancellation
/// propagates.
[[nodiscard]] coro::Task<MainLoopOutcome> main_loop(const domain::RuntimeConfig& config, Services services,
                                                    DriverValidationPort& validation, StopSignalPort& stop_signal);

}  // namespace app

#endif  // YADDNSC_APPLICATION_TASKS_MAIN_LOOP_H
