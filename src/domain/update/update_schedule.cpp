#include "update_schedule.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace domain {

namespace {

constexpr unsigned int MAX_BACKOFF_FAILURES = 30U;

/// Exponential backoff for consecutive failures without Retry-After:
/// 1st failure waits 1x update_interval, 2nd waits 2x, 3rd waits 4x, ...,
/// capped at max(update_interval, max_backoff).
[[nodiscard]] std::chrono::seconds compute_backoff_delay(const std::chrono::seconds update_interval,
                                                         const unsigned int consecutive_failures,
                                                         const std::chrono::seconds max_backoff) noexcept {
    const std::int64_t base = update_interval.count();
    if (base <= 0 || consecutive_failures <= 1U) {
        return std::chrono::seconds{base};
    }
    const std::int64_t cap = std::max<std::int64_t>(base, max_backoff.count());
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

[[nodiscard]] std::optional<UpdateSchedule::TimePoint> add_deadline(const UpdateSchedule::TimePoint start,
                                                                    const UpdateSchedule::Duration delay) noexcept {
    const auto elapsed = start.time_since_epoch();
    if (delay > UpdateSchedule::Duration::zero() && elapsed > UpdateSchedule::Duration::max() - delay) {
        return std::nullopt;
    }
    if (delay < UpdateSchedule::Duration::zero() && elapsed < UpdateSchedule::Duration::min() - delay) {
        return std::nullopt;
    }
    return UpdateSchedule::TimePoint{elapsed + delay};
}

[[nodiscard]] std::optional<UpdateSchedule::TimePoint> compute_next_start(
    const UpdateSchedule::TimePoint now, const UpdateSchedule::TimePoint current_next_start,
    const UpdateSchedule::Duration delay, const bool anchored_at_failure) noexcept {
    const auto schedule_from = anchored_at_failure ? now : current_next_start;
    const auto deadline = add_deadline(schedule_from, delay);
    if (!deadline) {
        return std::nullopt;
    }
    if (!anchored_at_failure && *deadline < now) {
        return now;
    }
    return deadline;
}

}  // namespace

UpdateSchedule::UpdateSchedule(const UpdateScheduleConfig config, const TimePoint start) noexcept
    : config_(config),
      // First cycle forced when the interval is positive: start one full
      // interval in the past, independent of system uptime.
      last_force_(config.force_interval > std::chrono::seconds::zero() ? start - config.force_interval : TimePoint{}),
      next_start_(start) {}

bool UpdateSchedule::should_force(const TimePoint cycle_start) const noexcept {
    if (config_.force_interval <= std::chrono::seconds::zero()) {
        return false;
    }
    return (cycle_start - last_force_) >= config_.force_interval;
}

UpdateSchedule::Step UpdateSchedule::advance(const CycleResult& result, const TimePoint cycle_start,
                                             const TimePoint now) noexcept {
    std::chrono::seconds delay = config_.update_interval;
    bool anchored_at_failure = false;
    bool retry_after_clamped = false;

    switch (result.status) {
        case CycleStatus::SUCCEEDED:
            consecutive_failures_ = 0U;
            if (result.was_forced) {
                last_force_ = now;
            }
            break;

        case CycleStatus::SKIPPED_NO_ADDRESS:
            if (result.retry_after > std::chrono::seconds::zero()) {
                retry_after_clamped = result.retry_after > config_.max_retry_after;
                delay = std::min(result.retry_after, config_.max_retry_after);
                anchored_at_failure = true;
            }
            break;

        case CycleStatus::FAILED:
            if (consecutive_failures_ < MAX_BACKOFF_FAILURES) {
                ++consecutive_failures_;
            }
            if (result.retry_after > std::chrono::seconds::zero()) {
                retry_after_clamped = result.retry_after > config_.max_retry_after;
                delay = std::min(result.retry_after, config_.max_retry_after);
                anchored_at_failure = true;
            } else {
                delay =
                    compute_backoff_delay(config_.update_interval, consecutive_failures_, config_.max_failure_backoff);
                anchored_at_failure = consecutive_failures_ > 1U;
            }
            break;

        case CycleStatus::DEFECT:
            if (consecutive_failures_ < MAX_BACKOFF_FAILURES) {
                ++consecutive_failures_;
            }
            // Preserve the restart policy: a defect keeps force updates due on
            // the next cycle and backs off across consecutive failures.
            last_force_ = config_.force_interval > std::chrono::seconds::zero() ? cycle_start - config_.force_interval
                                                                                : TimePoint{};
            delay = compute_backoff_delay(config_.update_interval, consecutive_failures_, config_.max_failure_backoff);
            anchored_at_failure = true;
            break;
    }

    const auto deadline = compute_next_start(now, next_start_, delay, anchored_at_failure);
    if (deadline) {
        next_start_ = *deadline;
    }
    return Step{.next_deadline = deadline, .retry_after_clamped = retry_after_clamped};
}

}  // namespace domain
