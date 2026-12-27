//
// app — the per-subdomain scheduling coroutine (implementation).
//

#include "subdomain_task.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <new>
#include <random>
#include <string_view>

#include "application/log_macros.h"
#include "application/services.h"
#include "application/tasks/update_task.h"
#include "coro/cancelled.h"
#include "coro/now.hpp"
#include "coro/scope.hpp"
#include "coro/sleep.hpp"
#include "domain/config/runtime_config.h"
#include "domain/dns/fqdn.h"
#include "domain/error/error.h"
#include "domain/update/update_schedule.h"
#include "domain/update/update_task.h"
#include "support/random_engine.hpp"

namespace app {

namespace {

/// Uniform random startup jitter in [0, min(max_jitter, update_interval / 2)].
/// Best-effort: returns 0ms if jitter is disabled or entropy seeding fails.
[[nodiscard]] std::chrono::milliseconds compute_startup_jitter(const std::chrono::milliseconds max_jitter,
                                                               const std::chrono::seconds update_interval) noexcept {
    if (max_jitter <= std::chrono::milliseconds::zero() || update_interval <= std::chrono::seconds::zero()) {
        return std::chrono::milliseconds::zero();
    }
    const auto half_interval = std::chrono::duration_cast<std::chrono::milliseconds>(update_interval) / 2;
    const auto cap = std::min(max_jitter, half_interval);
    if (cap <= std::chrono::milliseconds::zero()) {
        return std::chrono::milliseconds::zero();
    }
    try {
        std::uniform_int_distribution<std::int64_t> dist{0, cap.count()};
        return std::chrono::milliseconds{dist(support::random::engine())};
    } catch (...) {
        return std::chrono::milliseconds::zero();
    }
}

[[nodiscard]] std::chrono::seconds resolve_update_interval(const std::chrono::seconds configured,
                                                           const std::chrono::seconds configured_min,
                                                           const std::string_view fqdn, const LoggerPort& logger) {
    if (configured > std::chrono::seconds::zero()) {
        return configured;
    }
    const auto min_interval = std::max(std::chrono::seconds{1}, configured_min);
    // Configurations built without static validation still need a pacing wait.
    YLOG_WARN(logger, "Subdomain \"{}\" has non-positive update interval {}; clamping to minimum {}s", fqdn,
              configured.count(), min_interval.count());
    return min_interval;
}

/// Run one bounded update cycle and normalize timeouts, errors, and escaping
/// defects into a single CycleResult for the schedule state machine.
[[nodiscard]] coro::Task<domain::CycleResult> run_cycle(const domain::UpdateTask& task, const Services& services) {
    try {
        const auto outcome = co_await coro::with_timeout(services.policy.update_budget, update_task(task, services));
        if (outcome.timed_out) {
            YLOG_WARN(services.logger, "Update cycle for \"{}\" timed out after {}ms", task.fqdn,
                      services.policy.update_budget.count());
            co_return domain::CycleResult{.status = domain::CycleStatus::FAILED, .was_forced = task.force_update};
        }
        if (outcome->has_value()) {
            co_return domain::CycleResult{.status = domain::CycleStatus::SUCCEEDED, .was_forced = task.force_update};
        }
        const auto& error = outcome->error();
        const auto status = error.code == domain::UpdateError::Code::SKIPPED_NO_ADDRESS
                                ? domain::CycleStatus::SKIPPED_NO_ADDRESS
                                : domain::CycleStatus::FAILED;
        co_return domain::CycleResult{
            .status = status,
            .was_forced = task.force_update,
            .retry_after = error.retry_after,
        };
    } catch (const coro::Cancelled&) {
        YLOG_DEBUG(services.logger, "Subdomain task for \"{}\" stopped", task.fqdn);
        throw;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& error) {
        YLOG_ERROR(services.logger, "Update cycle for \"{}\" failed; retrying with backoff: {}", task.fqdn,
                   error.what());
        co_return domain::CycleResult{.status = domain::CycleStatus::DEFECT, .was_forced = task.force_update};
    } catch (...) {
        YLOG_ERROR(services.logger,
                   "Update cycle for \"{}\" failed with a non-standard exception; retrying with backoff", task.fqdn);
        co_return domain::CycleResult{.status = domain::CycleStatus::DEFECT, .was_forced = task.force_update};
    }
}

}  // namespace

coro::Task<void> subdomain_task(const domain::DomainConfig& domain, const domain::SubdomainConfig& subdomain,
                                const Services& services) {
    domain::UpdateTask task{
        .domain = domain,
        .subdomain = subdomain,
        .fqdn = domain::make_fqdn(domain.name, subdomain.name),
    };

    const auto update_interval = resolve_update_interval(subdomain.update_interval, services.policy.min_update_interval,
                                                         task.fqdn, services.logger);

    if (const auto jitter = compute_startup_jitter(services.policy.max_startup_jitter, update_interval);
        jitter > std::chrono::milliseconds::zero()) {
        YLOG_DEBUG(services.logger, "Delaying initial update for \"{}\" by {}ms", task.fqdn, jitter.count());
        co_await coro::sleep_for(jitter);
    }

    domain::UpdateSchedule schedule{
        domain::UpdateScheduleConfig{
            .update_interval = update_interval,
            .force_interval = domain.force_update,
            .max_failure_backoff = services.policy.max_failure_backoff,
            .max_retry_after = services.policy.max_retry_after,
        },
        co_await coro::current_time(),
    };

    for (;;) {
        const auto cycle_start = co_await coro::current_time();
        task.force_update = schedule.should_force(cycle_start);

        const auto result = co_await run_cycle(task, services);
        const auto step = schedule.advance(result, cycle_start, co_await coro::current_time());
        if (step.retry_after_clamped) {
            YLOG_WARN(services.logger, "Provider retry hint for \"{}\" is clamped from {}s to {}s", task.fqdn,
                      result.retry_after.count(), services.policy.max_retry_after.count());
        }
        if (!step.next_deadline) {
            YLOG_ERROR(services.logger, "Update schedule for \"{}\" exhausted the timer range", task.fqdn);
            co_return;
        }
        co_await coro::sleep_until(*step.next_deadline);
    }
}

}  // namespace app
