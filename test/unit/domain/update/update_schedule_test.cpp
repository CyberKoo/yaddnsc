//
// UpdateSchedule unit tests — domain::UpdateSchedule is a pure state machine
// over steady-clock time points and cycle results.
//

#include "domain/update/update_schedule.h"

#include <chrono>

#include <gtest/gtest.h>

namespace {

using namespace std::chrono_literals;
using domain::CycleResult;
using domain::CycleStatus;
using domain::UpdateSchedule;
using domain::UpdateScheduleConfig;

constexpr UpdateSchedule::TimePoint T0{};

TEST(UpdateSchedule, PlainIntervalAdvancesWithoutDrift) {
    UpdateSchedule schedule{UpdateScheduleConfig{.update_interval = 10s}, T0};

    // Cycle finishes 3s after start; next wake still aligns to t=10s.
    const auto step1 = schedule.advance(CycleResult{.status = CycleStatus::SUCCEEDED}, T0, T0 + 3s);
    ASSERT_TRUE(step1.next_deadline.has_value());
    EXPECT_EQ(*step1.next_deadline, T0 + 10s);
    EXPECT_FALSE(step1.retry_after_clamped);

    // Next cycle starts slightly late (10s + 50ms); next wake still aligns to t=20s.
    const auto step2 = schedule.advance(CycleResult{.status = CycleStatus::SUCCEEDED}, T0 + 10s + 50ms, T0 + 12s);
    ASSERT_TRUE(step2.next_deadline.has_value());
    EXPECT_EQ(*step2.next_deadline, T0 + 20s);
}

TEST(UpdateSchedule, OverrunningCycleClampsNextStartToNow) {
    UpdateSchedule schedule{UpdateScheduleConfig{.update_interval = 10s}, T0};

    // Cycle took 25s, already past the scheduled t=10s slot.
    const auto step = schedule.advance(CycleResult{.status = CycleStatus::SUCCEEDED}, T0, T0 + 25s);
    ASSERT_TRUE(step.next_deadline.has_value());
    EXPECT_EQ(*step.next_deadline, T0 + 25s);
}

TEST(UpdateSchedule, ForceUpdatePolicyTracksSuccessAndFailure) {
    UpdateSchedule disabled{UpdateScheduleConfig{.update_interval = 10s, .force_interval = 0s}, T0};
    EXPECT_FALSE(disabled.should_force(T0));
    EXPECT_FALSE(disabled.should_force(T0 + 100s));

    UpdateSchedule schedule{UpdateScheduleConfig{.update_interval = 10s, .force_interval = 20s}, T0};
    // First cycle is forced when force_interval > 0.
    EXPECT_TRUE(schedule.should_force(T0));

    // A failed forced cycle leaves force-update due on the next attempt.
    [[maybe_unused]] const auto failed =
        schedule.advance(CycleResult{.status = CycleStatus::FAILED, .was_forced = true}, T0, T0 + 1s);
    EXPECT_TRUE(schedule.should_force(T0 + 10s));

    // Once a forced cycle succeeds at t=11s, it is not due at t=30s and becomes due at t=31s.
    [[maybe_unused]] const auto ok =
        schedule.advance(CycleResult{.status = CycleStatus::SUCCEEDED, .was_forced = true}, T0 + 10s, T0 + 11s);
    EXPECT_FALSE(schedule.should_force(T0 + 30s));
    EXPECT_TRUE(schedule.should_force(T0 + 31s));
}

TEST(UpdateSchedule, ConsecutiveFailuresBackOffExponentiallyAndResetOnSuccess) {
    UpdateSchedule schedule{
        UpdateScheduleConfig{.update_interval = 10s, .max_failure_backoff = 35s},
        T0,
    };

    // Failure #1: 1x (10s) from scheduled start.
    const auto s1 = schedule.advance(CycleResult{.status = CycleStatus::FAILED}, T0, T0);
    ASSERT_TRUE(s1.next_deadline.has_value());
    EXPECT_EQ(*s1.next_deadline, T0 + 10s);

    // Failure #2: 2x (20s) anchored at failure time.
    const auto s2 = schedule.advance(CycleResult{.status = CycleStatus::FAILED}, T0 + 10s, T0 + 10s);
    ASSERT_TRUE(s2.next_deadline.has_value());
    EXPECT_EQ(*s2.next_deadline, T0 + 30s);

    // Failure #3: 4x -> capped at 35s.
    const auto s3 = schedule.advance(CycleResult{.status = CycleStatus::FAILED}, T0 + 30s, T0 + 30s);
    ASSERT_TRUE(s3.next_deadline.has_value());
    EXPECT_EQ(*s3.next_deadline, T0 + 65s);

    // Failure #4: stays capped at 35s.
    const auto s4 = schedule.advance(CycleResult{.status = CycleStatus::FAILED}, T0 + 65s, T0 + 65s);
    ASSERT_TRUE(s4.next_deadline.has_value());
    EXPECT_EQ(*s4.next_deadline, T0 + 100s);

    // Success resets backoff back to 10s.
    const auto s5 = schedule.advance(CycleResult{.status = CycleStatus::SUCCEEDED}, T0 + 100s, T0 + 100s);
    ASSERT_TRUE(s5.next_deadline.has_value());
    EXPECT_EQ(*s5.next_deadline, T0 + 110s);
}

TEST(UpdateSchedule, SkippedNoAddressDoesNotAdvanceBackoff) {
    UpdateSchedule schedule{UpdateScheduleConfig{.update_interval = 10s, .max_failure_backoff = 60s}, T0};

    const auto s1 = schedule.advance(CycleResult{.status = CycleStatus::SKIPPED_NO_ADDRESS}, T0, T0);
    ASSERT_TRUE(s1.next_deadline.has_value());
    EXPECT_EQ(*s1.next_deadline, T0 + 10s);

    const auto s2 = schedule.advance(CycleResult{.status = CycleStatus::SKIPPED_NO_ADDRESS}, T0 + 10s, T0 + 10s);
    ASSERT_TRUE(s2.next_deadline.has_value());
    EXPECT_EQ(*s2.next_deadline, T0 + 20s);
}

TEST(UpdateSchedule, RetryAfterOverridesBackoffAndClampsToPolicyCap) {
    UpdateSchedule schedule{UpdateScheduleConfig{.update_interval = 10s, .max_retry_after = 60s}, T0};

    const auto s1 = schedule.advance(CycleResult{.status = CycleStatus::FAILED, .retry_after = 45s}, T0, T0 + 2s);
    ASSERT_TRUE(s1.next_deadline.has_value());
    EXPECT_EQ(*s1.next_deadline, T0 + 47s);
    EXPECT_FALSE(s1.retry_after_clamped);

    const auto s2 =
        schedule.advance(CycleResult{.status = CycleStatus::FAILED, .retry_after = 120s}, T0 + 47s, T0 + 50s);
    ASSERT_TRUE(s2.next_deadline.has_value());
    EXPECT_EQ(*s2.next_deadline, T0 + 110s);
    EXPECT_TRUE(s2.retry_after_clamped);
}

TEST(UpdateSchedule, DefectBacksOffFromNowAndKeepsForceUpdateDue) {
    UpdateSchedule schedule{
        UpdateScheduleConfig{.update_interval = 10s, .force_interval = 60s, .max_failure_backoff = 100s},
        T0,
    };

    // Complete initial forced cycle so force-update is no longer due at t=10s.
    [[maybe_unused]] const auto initial =
        schedule.advance(CycleResult{.status = CycleStatus::SUCCEEDED, .was_forced = true}, T0, T0);
    EXPECT_FALSE(schedule.should_force(T0 + 10s));

    // A defect on an unforced cycle re-arms force-update and anchors backoff at now.
    const auto s1 = schedule.advance(CycleResult{.status = CycleStatus::DEFECT}, T0 + 10s, T0 + 12s);
    ASSERT_TRUE(s1.next_deadline.has_value());
    EXPECT_EQ(*s1.next_deadline, T0 + 22s);
    EXPECT_TRUE(schedule.should_force(T0 + 22s));

    // A second consecutive defect doubles the backoff to 20s.
    const auto s2 = schedule.advance(CycleResult{.status = CycleStatus::DEFECT}, T0 + 22s, T0 + 22s);
    ASSERT_TRUE(s2.next_deadline.has_value());
    EXPECT_EQ(*s2.next_deadline, T0 + 42s);
}

TEST(UpdateSchedule, OverflowingDeadlineReturnsNullopt) {
    const auto near_max = UpdateSchedule::TimePoint::max() - 5s;
    UpdateSchedule schedule{UpdateScheduleConfig{.update_interval = 10s}, near_max};

    const auto step = schedule.advance(CycleResult{.status = CycleStatus::SUCCEEDED}, near_max, near_max);
    EXPECT_FALSE(step.next_deadline.has_value());
}

}  // namespace
