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
#include <string_view>

#include "application/log_macros.h"
#include "application/services.h"
#include "application/tasks/update_task.h"
#include "coro/cancelled.h"
#include "coro/now.hpp"
#include "coro/scope.hpp"
#include "coro/sleep.hpp"
#include "coro/time.h"
#include "domain/config/runtime_config.h"
#include "domain/dns/fqdn.h"
#include "domain/error/error.h"
#include "domain/update/update_task.h"
#include "support/random_engine.hpp"

namespace app {

namespace {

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
        return std::chrono::milliseconds{dist(support::random::engine())};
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

struct NextSchedule {
    coro::Duration delay;
    bool anchored_at_failure{false};
    bool retry_after_clamped{false};
};

/// Pure scheduling policy for the next cycle after a completed or timed-out attempt.
[[nodiscard]] NextSchedule compute_cycle_schedule(int update_interval, bool succeeded, bool skipped_no_address,
                                                  int retry_after_seconds, unsigned int consecutive_failures,
                                                  const UpdatePolicy& policy) noexcept {
    if (retry_after_seconds > 0) {
        const auto requested = std::chrono::seconds{retry_after_seconds};
        const bool clamped = requested > policy.max_retry_after;
        return NextSchedule{
            .delay = std::min(requested, policy.max_retry_after),
            .anchored_at_failure = true,
            .retry_after_clamped = clamped,
        };
    }
    if (!succeeded && !skipped_no_address) {
        return NextSchedule{
            .delay = compute_backoff_delay(update_interval, consecutive_failures, policy.max_failure_backoff),
            .anchored_at_failure = consecutive_failures > 1U,
        };
    }
    return NextSchedule{
        .delay = std::chrono::seconds{update_interval},
        .anchored_at_failure = false,
    };
}

[[nodiscard]] std::optional<coro::TimePoint> compute_next_start(coro::TimePoint now, coro::TimePoint current_next_start,
                                                                coro::Duration delay,
                                                                bool anchored_at_failure) noexcept {
    const auto schedule_from = anchored_at_failure ? now : current_next_start;
    auto deadline = add_deadline(schedule_from, delay);
    if (!deadline) {
        return std::nullopt;
    }
    if (!anchored_at_failure && *deadline < now) {
        return now;
    }
    return deadline;
}

/// Pure cadence, force-update, and retry-backoff state machine for one subdomain.
class SubdomainSchedule {
public:
    struct Step {
        std::optional<coro::TimePoint> deadline;
        bool retry_after_clamped{false};
    };

    SubdomainSchedule(const int update_interval, const int force_interval, const UpdatePolicy& policy,
                      const coro::TimePoint start) noexcept
        : update_interval_(update_interval), force_interval_(force_interval), policy_(policy),
          // First cycle forced when the interval is positive: start one full
          // interval in the past, independent of system uptime.
          last_force_(force_interval > 0 ? start - std::chrono::seconds{force_interval} : coro::TimePoint{}),
          next_start_(start) {}

    /// A failed forced cycle remains due until publishing succeeds.
    [[nodiscard]] bool should_force(const coro::TimePoint cycle_start) const noexcept {
        if (force_interval_ <= 0) {
            return false;
        }
        return std::chrono::duration_cast<std::chrono::seconds>(cycle_start - last_force_).count() >= force_interval_;
    }

    [[nodiscard]] Step on_cycle_finished(const bool succeeded, const bool skipped_no_address, const bool was_forced,
                                         const int retry_after_seconds, const coro::TimePoint now) noexcept {
        if (succeeded) {
            consecutive_failures_ = 0;
            if (was_forced) {
                last_force_ = now;
            }
        } else if (!skipped_no_address && consecutive_failures_ < MAX_BACKOFF_FAILURES) {
            ++consecutive_failures_;
        }

        const auto schedule = compute_cycle_schedule(update_interval_, succeeded, skipped_no_address,
                                                     retry_after_seconds, consecutive_failures_, policy_);
        const auto deadline = compute_next_start(now, next_start_, schedule.delay, schedule.anchored_at_failure);
        if (deadline) {
            next_start_ = *deadline;
        }
        return Step{.deadline = deadline, .retry_after_clamped = schedule.retry_after_clamped};
    }

    [[nodiscard]] std::optional<coro::TimePoint> on_defect(const coro::TimePoint cycle_start,
                                                           const coro::TimePoint now) noexcept {
        if (consecutive_failures_ < MAX_BACKOFF_FAILURES) {
            ++consecutive_failures_;
        }
        // Preserve the restart policy: a defect keeps force updates due on the
        // next cycle and backs off across consecutive failures.
        last_force_ = force_interval_ > 0 ? cycle_start - std::chrono::seconds{force_interval_} : coro::TimePoint{};
        const auto delay = compute_backoff_delay(update_interval_, consecutive_failures_, policy_.max_failure_backoff);
        const auto deadline = compute_next_start(now, next_start_, delay, /*anchored_at_failure=*/true);
        if (deadline) {
            next_start_ = *deadline;
        }
        return deadline;
    }

private:
    int update_interval_;
    int force_interval_;
    UpdatePolicy policy_;
    coro::TimePoint last_force_;
    // Scheduled cycle start; plain intervals advance in whole steps so neither
    // cycle duration nor timer latency drifts the long-run cadence.
    coro::TimePoint next_start_;
    unsigned int consecutive_failures_{0};
};

[[nodiscard]] int resolve_update_interval(const int configured, const int configured_min, const std::string_view fqdn,
                                          const LoggerPort& logger) {
    const int min_interval = std::max(1, configured_min);
    if (configured > 0) {
        return configured;
    }
    // Configurations built without static validation still need a pacing wait.
    YLOG_WARN(logger, "Subdomain \"{}\" has non-positive update interval {}; clamping to minimum {}s", fqdn, configured,
              min_interval);
    return min_interval;
}

}  // namespace

coro::Task<void> subdomain_task(const domain::DomainConfig& domain, const domain::SubdomainConfig& subdomain,
                                const Services& services) {
    domain::UpdateTask task{
        .domain = domain,
        .subdomain = subdomain,
        .fqdn = domain::make_fqdn(domain.name, subdomain.name),
    };

    const int update_interval = resolve_update_interval(static_cast<int>(subdomain.update_interval.count()),
                                                        static_cast<int>(services.policy.min_update_interval.count()),
                                                        task.fqdn, services.logger);

    if (const auto jitter = compute_startup_jitter(services.policy.max_startup_jitter, update_interval);
        jitter > std::chrono::milliseconds::zero()) {
        YLOG_DEBUG(services.logger, "Delaying initial update for \"{}\" by {}ms", task.fqdn, jitter.count());
        co_await coro::sleep_for(jitter);
    }

    SubdomainSchedule schedule{update_interval, static_cast<int>(domain.force_update.count()), services.policy,
                               co_await coro::current_time()};
    for (;;) {
        const auto cycle_start = co_await coro::current_time();
        std::optional<coro::TimePoint> next_deadline;
        bool defect = false;
        try {
            task.force_update = schedule.should_force(cycle_start);

            const auto outcome =
                co_await coro::with_timeout(services.policy.update_budget, update_task(task, services));
            if (outcome.timed_out) {
                YLOG_WARN(services.logger, "Update cycle for \"{}\" timed out after {}ms", task.fqdn,
                          services.policy.update_budget.count());
            }

            const bool succeeded = !outcome.timed_out && outcome->has_value();
            const bool skipped_no_address = !outcome.timed_out && !outcome->has_value() &&
                                            outcome->error().code == domain::UpdateError::Code::SKIPPED_NO_ADDRESS;
            const int retry_after_seconds = (!outcome.timed_out && !outcome->has_value())
                                                ? static_cast<int>(outcome->error().retry_after.count())
                                                : 0;

            const auto step = schedule.on_cycle_finished(succeeded, skipped_no_address, task.force_update,
                                                         retry_after_seconds, co_await coro::current_time());
            if (step.retry_after_clamped) {
                YLOG_WARN(services.logger, "Provider retry hint for \"{}\" is clamped from {}s to {}s", task.fqdn,
                          retry_after_seconds, services.policy.max_retry_after.count());
            }
            next_deadline = step.deadline;
        } catch (const coro::Cancelled&) {
            YLOG_DEBUG(services.logger, "Subdomain task for \"{}\" stopped", task.fqdn);
            throw;
        } catch (const std::exception& error) {
            YLOG_ERROR(services.logger, "Update cycle for \"{}\" failed; retrying with backoff: {}", task.fqdn,
                       error.what());
            defect = true;
        } catch (...) {
            YLOG_ERROR(services.logger,
                       "Update cycle for \"{}\" failed with a non-standard exception; retrying with backoff",
                       task.fqdn);
            defect = true;
        }

        if (defect) {
            next_deadline = schedule.on_defect(cycle_start, co_await coro::current_time());
        }
        if (!next_deadline) {
            YLOG_ERROR(services.logger, "Update schedule for \"{}\" exhausted the timer range", task.fqdn);
            co_return;
        }
        co_await coro::sleep_until(*next_deadline);
    }
}

}  // namespace app
