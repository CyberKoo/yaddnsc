//
// app — the per-subdomain scheduling coroutine (implementation).
//

#include "subdomain_task.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <expected>
#include <optional>
#include <random>

#include "application/log_macros.h"
#include "application/services.h"
#include "application/tasks/update_task.h"
#include "coro/cancelled.h"
#include "coro/now.hpp"
#include "coro/scope.hpp"
#include "coro/sleep.hpp"
#include "coro/time.h"
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "domain/fqdn.h"
#include "domain/update/update_task.h"
#include "support/util/random_engine.hpp"

#include "min_update_interval.h"

namespace app {

namespace {

/// A failed forced cycle remains due until publishing succeeds.
[[nodiscard]] bool evaluate_force(int force_interval, coro::TimePoint last_force, coro::TimePoint now) noexcept {
    if (force_interval <= 0) {
        return false;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_force).count();
    return elapsed >= force_interval;
}

constexpr auto MAX_RETRY_AFTER = std::chrono::hours{1};
constexpr unsigned int MAX_BACKOFF_FAILURES = 30U;

/// Uniform random startup jitter in [0, min(max_jitter, update_interval / 2)].
/// Best-effort: returns 0ms if jitter is disabled or entropy seeding fails.
[[nodiscard]] std::chrono::milliseconds compute_startup_jitter(std::chrono::milliseconds max_jitter,
                                                                 int update_interval) noexcept {
    if (max_jitter <= std::chrono::milliseconds::zero() || update_interval <= 0) {
        return std::chrono::milliseconds::zero();
    }
    const auto half_interval = std::chrono::milliseconds{static_cast<std::int64_t>(update_interval) * 500};
    const auto cap = std::min(max_jitter, half_interval);
    if (cap <= std::chrono::milliseconds::zero()) {
        return std::chrono::milliseconds::zero();
    }
    try {
        std::uniform_int_distribution<std::int64_t> dist{0, cap.count()};
        return std::chrono::milliseconds{dist(Utils::Random::engine())};
    } catch (...) {
        return std::chrono::milliseconds::zero();
    }
}

/// Exponential backoff for consecutive upstream failures without Retry-After:
/// 1st failure waits 1x update_interval, 2nd waits 2x, 3rd waits 4x, ...,
/// capped at max(update_interval, max_backoff).
[[nodiscard]] coro::Duration compute_backoff_delay(int update_interval, unsigned int consecutive_failures,
                                                   std::chrono::seconds max_backoff) noexcept {
    const std::int64_t base = update_interval;
    const std::int64_t cap = std::max<std::int64_t>(base, max_backoff.count());
    if (consecutive_failures <= 1U) {
        return std::chrono::seconds{base};
    }
    std::int64_t delay = base;
    for (unsigned int step = 1U; step < consecutive_failures; ++step) {
        if (delay >= cap / 2) {
            delay = cap;
            break;
        }
        delay *= 2;
    }
    return std::chrono::seconds{delay};
}

[[nodiscard]] std::optional<coro::TimePoint> add_deadline(coro::TimePoint start, coro::Duration delay) noexcept {
    const auto elapsed = start.time_since_epoch();
    if (delay > coro::Duration::zero() && elapsed > coro::Duration::max() - delay) {
        return std::nullopt;
    }
    if (delay < coro::Duration::zero() && elapsed < coro::Duration::min() - delay) {
        return std::nullopt;
    }
    return coro::TimePoint{elapsed + delay};
}

}  // namespace

coro::Task<void> subdomain_task(const domain::DomainConfig& domain, const domain::SubdomainConfig& subdomain,
                                const Services& services) {
    domain::SubdomainConfig effective = subdomain;
    domain::UpdateTask task{
        .domain = domain,
        .subdomain = effective,
        .fqdn = domain::make_fqdn(domain.name, subdomain.name),
    };

    // Configurations built without static validation still need a pacing wait.
    if (effective.update_interval <= 0) {
        YLOG_WARN(services.logger,
                  "Subdomain \"{}\" has a non-positive update interval ({}); clamping to the minimum {}s", task.fqdn,
                  effective.update_interval, YADDNSC_MIN_UPDATE_INTERVAL);
        effective.update_interval = YADDNSC_MIN_UPDATE_INTERVAL;
    }

    const int force_interval = domain.force_update;
    const int update_interval = effective.update_interval;

    if (const auto jitter = compute_startup_jitter(services.policy.max_startup_jitter, update_interval);
        jitter > std::chrono::milliseconds::zero()) {
        YLOG_DEBUG(services.logger, "Delaying initial update for \"{}\" by {}ms", task.fqdn, jitter.count());
        co_await coro::sleep_for(jitter);
    }

    // First cycle forced when the interval is positive: start one full interval
    // in the past, so the elapsed time never depends on system uptime.
    coro::TimePoint last_force =
        force_interval > 0 ? co_await coro::current_time() - std::chrono::seconds(force_interval) : coro::TimePoint{};

    // Scheduled cycle start; the plain interval advances it in whole steps
    // instead of re-sampling the clock after each wake-up.
    coro::TimePoint next_start = co_await coro::current_time();
    unsigned int consecutive_failures = 0;

    for (;;) {
        // The plain interval is anchored at the scheduled cycle start, not at
        // the time the timer actually fired: a slow cycle or a late wake-up
        // shortens the following wait, so neither the cycle duration nor timer
        // latency accumulates into the long-run cadence. A cycle that overran
        // its interval is followed by an immediate one, and the schedule
        // restarts there instead of catching up with a burst of cycles.
        const auto cycle_start = co_await coro::current_time();
        try {
            task.force_update = evaluate_force(force_interval, last_force, cycle_start);

            const auto outcome = co_await coro::with_timeout(services.policy.update_budget,
                                                             [&task, &services]() -> coro::Task<UpdateCycleOutcome> {
                                                                 co_return co_await update_task(task, services);
                                                             });

            const bool succeeded = !outcome.timed_out && outcome->has_value();
            const bool skipped_no_address = !outcome.timed_out && !outcome->has_value() &&
                                            outcome->error().code == domain::UpdateError::Code::SKIPPED_NO_ADDRESS;
            const bool has_retry_after =
                !outcome.timed_out && !outcome->has_value() && outcome->error().retry_after_seconds > 0;

            if (succeeded) {
                consecutive_failures = 0;
                if (task.force_update) {
                    last_force = co_await coro::current_time();
                }
            } else if (!skipped_no_address && consecutive_failures < MAX_BACKOFF_FAILURES) {
                ++consecutive_failures;
            }

            if (has_retry_after && std::chrono::seconds(outcome->error().retry_after_seconds) > MAX_RETRY_AFTER) {
                YLOG_WARN(services.logger, "Provider retry hint for \"{}\" is clamped from {}s to {}s", task.fqdn,
                          outcome->error().retry_after_seconds,
                          std::chrono::duration_cast<std::chrono::seconds>(MAX_RETRY_AFTER).count());
            }

            // Provider retry_after and backed-off retries start at failure and
            // restart the schedule there; the plain interval continues from the
            // scheduled start.
            coro::Duration delay = std::chrono::seconds{update_interval};
            bool anchored_at_failure = false;
            if (has_retry_after) {
                delay = std::min(std::chrono::seconds(outcome->error().retry_after_seconds),
                                 std::chrono::duration_cast<std::chrono::seconds>(MAX_RETRY_AFTER));
                anchored_at_failure = true;
            } else if (!succeeded && !skipped_no_address) {
                delay = compute_backoff_delay(update_interval, consecutive_failures,
                                              services.policy.max_failure_backoff);
                anchored_at_failure = consecutive_failures > 1U;
            }

            const auto now = co_await coro::current_time();
            const auto schedule_from = anchored_at_failure ? now : next_start;
            const auto deadline = add_deadline(schedule_from, delay);
            if (!deadline) {
                YLOG_ERROR(services.logger, "Update schedule for \"{}\" exhausted the timer range", task.fqdn);
                co_return;
            }
            next_start = *deadline;
            if (!anchored_at_failure && next_start < now) {
                next_start = now;
            }

            co_await coro::sleep_until(next_start);
            continue;
        } catch (const coro::Cancelled&) {
            YLOG_DEBUG(services.logger, "Subdomain task for \"{}\" stopped", task.fqdn);
            throw;
        } catch (const std::exception& error) {
            YLOG_ERROR(services.logger, "Update cycle for \"{}\" failed; retrying after the update interval: {}",
                       task.fqdn, error.what());
        } catch (...) {
            YLOG_ERROR(
                services.logger,
                "Update cycle for \"{}\" failed with a non-standard exception; retrying after the update interval",
                task.fqdn);
        }

        // Preserve the former restart policy: a defect makes the next cycle
        // forced when force updates are enabled, and backs off across repeated
        // consecutive failures.
        if (consecutive_failures < MAX_BACKOFF_FAILURES) {
            ++consecutive_failures;
        }
        last_force = force_interval > 0 ? cycle_start - std::chrono::seconds(force_interval) : coro::TimePoint{};
        const auto delay =
            compute_backoff_delay(update_interval, consecutive_failures, services.policy.max_failure_backoff);
        const auto now = co_await coro::current_time();
        const auto deadline = add_deadline(now, delay);
        if (!deadline) {
            YLOG_ERROR(services.logger, "Update schedule for \"{}\" exhausted the timer range", task.fqdn);
            co_return;
        }
        next_start = *deadline;
        co_await coro::sleep_until(next_start);
    }
}

}  // namespace app
