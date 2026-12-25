//
// app — the daemon's main loop (implementation).
//

#include "main_loop.h"

#include <cstddef>
#include <string>
#include <vector>

#include "application/config_validation.h"
#include "application/log_macros.h"
#include "application/ports/driver_validation.h"
#include "application/ports/stop_signal.h"
#include "application/services.h"
#include "application/tasks/subdomain_task.h"
#include "coro/cancel_scope.h"
#include "coro/cancel_slot.hpp"
#include "coro/fwd.h"
#include "coro/nursery.hpp"
#include "coro/with_nursery.hpp"
#include "domain/config/runtime_config.h"

namespace app {

namespace {

/// The process adapter latches the request and handles repeated Ctrl-C itself.
coro::Task<void> watch_stop(StopSignalPort& stop_signal, const LoggerPort& logger, coro::CancelSlot& work_cancel) {
    co_await stop_signal.wait_for_stop();
    YLOG_INFO(logger, "Received stop signal, shutting down...");
    work_cancel.cancel();
}

/// Number of configured subdomain records — the unit the work phase announces
/// and the one the exit status reasons about.
[[nodiscard]] std::size_t count_records(const domain::RuntimeConfig& config) noexcept {
    std::size_t total = 0;
    for (const auto& domain : config.domains) {
        total += domain.subdomains.size();
    }
    return total;
}

/// Validate driver-side parameters before spawning any subdomain update task.
/// Returns true when startup may proceed; false on stop request or rejection.
[[nodiscard]] coro::Task<bool> validate_startup(const domain::RuntimeConfig& config, const Services& services,
                                                DriverValidationPort& validation, const StopSignalPort& stop_signal,
                                                coro::CancelScope& scope) {
    if (stop_signal.stop_requested()) {
        co_return false;
    }
    scope.throw_if_cancelled();

    // Missing optional validation is compatible; explicit rejection
    // stops startup before any update task is spawned.
    const auto validated = co_await validate_driver_configs(validation, config, ConfigValidationMode::WARN_AND_CONTINUE,
                                                            services.policy.driver_validation_budget);
    for (const auto& driver : validated.unchecked_drivers) {
        YLOG_WARN(services.logger,
                  "Driver '{}' provides no configuration validation; its driver_params were not checked", driver);
    }
    if (!validated.rejection.empty()) {
        YLOG_CRITICAL(services.logger, "{}", validated.rejection);
        co_return false;
    }
    co_return !stop_signal.stop_requested();
}

void spawn_subdomain_loops(coro::Nursery& work, const domain::RuntimeConfig& config, const Services& services) {
    YLOG_INFO(services.logger, "Starting update loops for {} records", count_records(config));
    for (const auto& domain : config.domains) {
        for (const auto& subdomain : domain.subdomains) {
            work.spawn(subdomain_task(domain, subdomain, services));
        }
    }
}

/// Validate driver configs, then supervise one update loop per subdomain until
/// stop is requested or every task exits.
[[nodiscard]] coro::Task<bool> run_update_loops(const domain::RuntimeConfig& config, const Services& services,
                                                DriverValidationPort& validation, const StopSignalPort& stop_signal,
                                                coro::CancelSlot& work_cancel) {
    bool started = false;
    co_await coro::with_nursery(
        coro::CancelSlot::Bind{},
        [&](coro::Nursery& work, coro::CancelSlot::Bind& binding) -> coro::Task<void> {
            // Keep work_cancel bound to work.scope() for the whole supervised
            // phase so watch_stop cancels both validation and running loops.
            binding = work_cancel.bind(work.scope());
            if (!co_await validate_startup(config, services, validation, stop_signal, work.scope())) {
                work.cancel();
                co_return;
            }
            started = true;
            spawn_subdomain_loops(work, config, services);
        },
        coro::NurseryPolicy::SUPERVISOR);
    co_return started;
}

[[nodiscard]] MainLoopOutcome classify_outcome(const std::size_t task_count, const bool ran_updates,
                                               const bool stop_requested, const LoggerPort& logger) {
    if (!ran_updates && !stop_requested) {
        // run_update_loops returns false only when validation rejected the
        // configuration; the rejection itself is already logged. Fail startup
        // so a supervisor does not restart into the same mistake.
        return MainLoopOutcome::CONFIGURATION_REJECTED;
    }
    if (task_count > 0 && !stop_requested) {
        // Defensive: subdomain tasks retry failed cycles after defects, so a
        // normal return here means every task retired without a shutdown
        // request. Exit with failure so a supervisor (Restart=on-failure)
        // restarts the daemon instead of leaving a husk.
        YLOG_CRITICAL(logger, "All subdomain tasks have died; exiting with a failure status");
        return MainLoopOutcome::UPDATE_TASKS_ENDED;
    }
    return MainLoopOutcome::GRACEFUL_SHUTDOWN;
}

}  // namespace

coro::Task<MainLoopOutcome> main_loop(const domain::RuntimeConfig& config, Services services,
                                      DriverValidationPort& validation, StopSignalPort& stop_signal) {
    const std::size_t task_count = count_records(config);
    coro::CancelSlot work_cancel;
    bool ran_updates = false;

    co_await coro::with_nursery([&](coro::Nursery& session) -> coro::Task<void> {
        session.spawn(watch_stop(stop_signal, services.logger, work_cancel));
        ran_updates = co_await run_update_loops(config, services, validation, stop_signal, work_cancel);
        session.cancel();
    });

    YLOG_INFO(services.logger, "All tasks drained, shutting down");
    co_return classify_outcome(task_count, ran_updates, stop_signal.stop_requested(), services.logger);
}

}  // namespace app
