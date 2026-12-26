#ifndef YADDNSC_DOMAIN_UPDATE_UPDATE_SCHEDULE_H
#define YADDNSC_DOMAIN_UPDATE_UPDATE_SCHEDULE_H

#include <chrono>
#include <optional>

namespace domain {

/// Outcome classification of one update cycle as seen by the pacing state machine.
enum class CycleStatus {
    SUCCEEDED,           ///< Record was verified unchanged or published successfully
    SKIPPED_NO_ADDRESS,  ///< No local address could be obtained; does not advance backoff
    FAILED,              ///< Timeout or upstream/driver failure; backs off unless Retry-After overrides
    DEFECT,              ///< Unexpected exception escaped the cycle; backs off and keeps force-update due
};

/// Result of one executed update cycle passed into UpdateSchedule::advance.
struct CycleResult {
    CycleStatus status{CycleStatus::FAILED};
    bool was_forced{false};
    std::chrono::seconds retry_after{0};
};

/// Immutable pacing limits for one subdomain schedule.
struct UpdateScheduleConfig {
    std::chrono::seconds update_interval{60};
    std::chrono::seconds force_interval{0};
    std::chrono::seconds max_failure_backoff{3600};
    std::chrono::seconds max_retry_after{3600};
};

/// Pure cadence, force-update, and retry-backoff state machine for one subdomain.
///
/// Uses std::chrono steady-clock value types without reading any system clock:
/// callers supply `cycle_start` and `now` explicitly. Plain intervals advance
/// from the scheduled start so neither cycle duration nor timer latency drifts
/// the long-run cadence.
class UpdateSchedule {
public:
    using TimePoint = std::chrono::steady_clock::time_point;
    using Duration = std::chrono::steady_clock::duration;

    struct Step {
        std::optional<TimePoint> next_deadline;
        bool retry_after_clamped{false};
    };

    UpdateSchedule(UpdateScheduleConfig config, TimePoint start) noexcept;

    /// True when a force-update cycle is due at `cycle_start`.
    /// The first cycle is forced whenever `force_interval > 0`, and a failed
    /// forced cycle stays due until publication succeeds.
    [[nodiscard]] bool should_force(TimePoint cycle_start) const noexcept;

    /// Advance the schedule after a cycle finishes or fails, returning the next
    /// wake deadline (or std::nullopt if it would overflow TimePoint).
    [[nodiscard]] Step advance(const CycleResult& result, TimePoint cycle_start, TimePoint now) noexcept;

private:
    UpdateScheduleConfig config_;
    TimePoint last_force_;
    TimePoint next_start_;
    unsigned int consecutive_failures_{0};
};

}  // namespace domain

#endif  // YADDNSC_DOMAIN_UPDATE_UPDATE_SCHEDULE_H
