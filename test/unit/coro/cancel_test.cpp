//
// Coroutine runtime — cancellation combinators and sleep cancellation.
//
// NOTE: ASSERT_* macros expand to `return;`, which is ill-formed inside a
// coroutine body; these tests use EXPECT_* only.
//

#include <array>
#include <atomic>
#include <chrono>
#include <compare>
#include <coroutine>
#include <exception>
#include <initializer_list>
#include <ratio>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include "coro/bounded_race.hpp"
#include "coro/cancel_slot.hpp"
#include "coro/coro.h"
#include "coro/detail/time_math.hpp"

namespace {

using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// with_timeout
// ---------------------------------------------------------------------------

TEST(CancelScope, with_timeout_DeadlineFires_CancelsBodyAndAbsorbs) {
    bool body_saw_cancellation = false;
    bool outcome_reported_timeout = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    const auto start = clock.now();

    auto task = [&body_saw_cancellation, &outcome_reported_timeout]() -> coro::Task<void> {
        auto outcome = co_await coro::with_timeout(100ms, [&body_saw_cancellation]() -> coro::Task<void> {
            try {
                co_await coro::sleep_for(10s);
            } catch (const coro::Cancelled&) {
                body_saw_cancellation = true;
                throw;
            }
            co_return;
        });
        outcome_reported_timeout = outcome.timed_out;
        // The combinator returns normally even though the scope was cancelled.
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(body_saw_cancellation);
    EXPECT_TRUE(outcome_reported_timeout);
    EXPECT_EQ(clock.now() - start, 100ms);
}

TEST(CancelScope, with_timeout_DeadlineFires_DoesNotLeakToOuterScope) {
    bool after_timeout_ran = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};

    auto task = [&after_timeout_ran]() -> coro::Task<void> {
        [[maybe_unused]] const auto ignored = co_await coro::with_timeout(10ms, []() -> coro::Task<void> {
            co_await coro::sleep_for(1s);
            co_return;
        });
        // If the timeout had propagated, this sleep would be cancelled too.
        co_await coro::sleep_for(50ms);
        after_timeout_ran = true;
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(after_timeout_ran);
}

TEST(CancelScope, with_timeout_BodyFinishesEarly_RemovesDeadline) {
    int completed = 0;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    const auto start = clock.now();

    auto task = [&completed]() -> coro::Task<void> {
        auto outcome = co_await coro::with_timeout(10s, []() -> coro::Task<int> {
            co_await coro::sleep_for(100ms);
            co_return 5;
        });
        EXPECT_FALSE(outcome.timed_out);
        EXPECT_TRUE(outcome.has_value());
        if (outcome.has_value()) {
            completed = *outcome;
        }
        co_return;
    };

    coro::run(loop, task());
    EXPECT_EQ(completed, 5);
    EXPECT_EQ(clock.now() - start, 100ms);
}

// ---------------------------------------------------------------------------
// with_deadline
// ---------------------------------------------------------------------------

TEST(CancelScope, with_deadline_DeadlineReached_CancelsBody) {
    bool timed_out = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    const auto deadline = clock.now() + 40ms;

    auto task = [&timed_out, deadline]() -> coro::Task<void> {
        auto outcome = co_await coro::with_deadline(deadline, []() -> coro::Task<void> {
            co_await coro::sleep_for(5s);
            co_return;
        });
        timed_out = outcome.timed_out;
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(timed_out);
    EXPECT_EQ(clock.now(), deadline);
}

TEST(CancelScope, with_deadline_NotReached_CompletesNormally) {
    bool completed = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};

    auto task = [&completed, &clock]() -> coro::Task<void> {
        auto outcome = co_await coro::with_deadline(clock.now() + 100ms, []() -> coro::Task<void> {
            co_await coro::sleep_for(10ms);
            co_return;
        });
        completed = outcome.completed;
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(completed);
}

TEST(CancelScope, WithTimeout_BodyDefect_PropagatesAndRemovesTimer) {
    coro::ManualClock clock;
    coro::Loop loop{clock};
    bool caught = false;
    auto task = [&caught]() -> coro::Task<void> {
        try {
            co_await coro::with_timeout(10ms, []() -> coro::Task<void> {
                co_await coro::sleep_for(1ms);
                throw std::runtime_error("body defect");
            });
        } catch (const std::runtime_error&) {
            caught = true;
        }
        // Passing the former deadline must not cancel the caller.
        co_await coro::sleep_for(20ms);
    };
    coro::run(loop, task());
    EXPECT_TRUE(caught);
    EXPECT_EQ(clock.now().time_since_epoch(), 21ms);
}

TEST(CancelScope, WithDeadline_AncestorDeadlineFires_PropagatesThroughInnerScope) {
    coro::ManualClock clock;
    coro::Loop loop{clock};
    bool inner_returned = false;
    auto task = [&]() -> coro::Task<void> {
        const auto outcome = co_await coro::with_deadline(clock.now() + 10ms, [&]() -> coro::Task<void> {
            co_await coro::with_deadline(clock.now() + 100ms,
                                         []() -> coro::Task<void> { co_await coro::sleep_for(1s); });
            inner_returned = true;
        });
        EXPECT_TRUE(outcome.timed_out);
        EXPECT_TRUE(outcome.cancelled);
        EXPECT_FALSE(outcome.completed);
    };
    coro::run(loop, task());
    EXPECT_FALSE(inner_returned);
    EXPECT_EQ(clock.now().time_since_epoch(), 10ms);
}

// ---------------------------------------------------------------------------
// with_cancel_scope: cancellation requested by hand
// ---------------------------------------------------------------------------

TEST(CancelScope, with_cancel_scope_CancelledByPeer_StopsBody) {
    bool victim_cancelled = false;
    bool canceller_saw_scope = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::CancelScope* victim_scope = nullptr;

    auto victim = [&victim_cancelled, &victim_scope]() -> coro::Task<void> {
        auto outcome = co_await coro::with_cancel_scope(
            [&victim_cancelled, &victim_scope](coro::CancelScope& scope) -> coro::Task<void> {
                victim_scope = &scope;
                struct ClearBorrow {
                    coro::CancelScope*& pointer;
                    ~ClearBorrow() noexcept { pointer = nullptr; }
                };
                const ClearBorrow clear{victim_scope};
                try {
                    co_await coro::sleep_for(10s);

                } catch (const coro::Cancelled&) {
                    victim_cancelled = true;

                    throw;
                }
                co_return;
            });
        EXPECT_FALSE(outcome.timed_out);
        co_return;
    };
    auto canceller = [&canceller_saw_scope, &victim_scope]() -> coro::Task<void> {
        co_await coro::sleep_for(5ms);
        canceller_saw_scope = victim_scope != nullptr;
        if (victim_scope != nullptr) {
            victim_scope->cancel();
        }
        co_return;
    };
    auto task = [&victim, &canceller]() -> coro::Task<void> {
        co_await coro::with_nursery([&victim, &canceller](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(victim());
            group.spawn(canceller());
            co_return;
        });
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(canceller_saw_scope);
    EXPECT_TRUE(victim_cancelled);
    EXPECT_EQ(victim_scope, nullptr);
}

// ---------------------------------------------------------------------------
// non_cancellable: cleanup survives an outer cancellation
// ---------------------------------------------------------------------------

TEST(CancelScope, non_cancellable_OuterCancel_CleanupStillCompletes) {
    bool first_await_cancelled = false;
    bool cleanup_completed = false;
    bool shield_reported_cancelled = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};

    auto task = [&first_await_cancelled, &cleanup_completed, &shield_reported_cancelled]() -> coro::Task<void> {
        [[maybe_unused]] const auto ignored = co_await coro::with_timeout(
            10ms, [&first_await_cancelled, &cleanup_completed, &shield_reported_cancelled]() -> coro::Task<void> {
                try {
                    co_await coro::sleep_for(1s);

                } catch (const coro::Cancelled&) {
                    first_await_cancelled = true;
                }
                // Cleanup runs under a shield: the outer cancellation must not
                // reach it, so this sleep completes normally.
                auto shielded = co_await coro::non_cancellable(
                    [&shield_reported_cancelled](coro::CancelScope& shield) -> coro::Task<int> {
                        shield_reported_cancelled = shield.cancelled();
                        co_await coro::sleep_for(50ms);
                        co_return 1;
                    });
                cleanup_completed = shielded.has_value() && *shielded == 1;
                co_return;
            });
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(first_await_cancelled);
    EXPECT_FALSE(shield_reported_cancelled);
    EXPECT_TRUE(cleanup_completed);
}

// ---------------------------------------------------------------------------
// nested scope propagation
// ---------------------------------------------------------------------------

TEST(CancelScope, with_cancel_scope_NestedScope_OuterCancelPropagatesToInner) {
    bool inner_sleep_cancelled = false;
    bool inner_reported_cancelled = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};

    auto task = [&inner_sleep_cancelled, &inner_reported_cancelled]() -> coro::Task<void> {
        [[maybe_unused]] const auto ignored = co_await coro::with_timeout(
            10ms, [&inner_sleep_cancelled, &inner_reported_cancelled]() -> coro::Task<void> {
                auto inner =
                    co_await coro::with_cancel_scope([&inner_sleep_cancelled](coro::CancelScope&) -> coro::Task<void> {
                        try {
                            co_await coro::sleep_for(1s);

                        } catch (const coro::Cancelled&) {
                            inner_sleep_cancelled = true;

                            throw;
                        }
                        co_return;
                    });
                inner_reported_cancelled = inner.cancelled;
                co_return;
            });
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(inner_sleep_cancelled);
    EXPECT_FALSE(inner_reported_cancelled);  // ancestor cancellation never returns an inner outcome
}

TEST(CancelScope, non_cancellable_UnderCancelledScope_StillCompletes) {
    bool inner_completed = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};

    auto task = [&inner_completed]() -> coro::Task<void> {
        [[maybe_unused]] const auto ignored =
            co_await coro::with_timeout(10ms, [&inner_completed]() -> coro::Task<void> {
                try {
                    co_await coro::sleep_for(1s);
                } catch (const coro::Cancelled&) {
                }
                auto shielded =
                    co_await coro::non_cancellable([&inner_completed](coro::CancelScope&) -> coro::Task<void> {
                        co_await coro::sleep_for(20ms);
                        inner_completed = true;
                        co_return;
                    });
                EXPECT_TRUE(shielded.completed);
                co_return;
            });
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(inner_completed);
}

// ---------------------------------------------------------------------------
// sleep: cancellation, the zero-delay path and deadline accuracy
// ---------------------------------------------------------------------------

TEST(Sleep, sleep_for_InsideCancelledScope_ThrowsCancelled) {
    bool cancelled = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    const auto start = clock.now();

    auto task = [&cancelled]() -> coro::Task<void> {
        [[maybe_unused]] const auto ignored =
            co_await coro::with_cancel_scope([&cancelled](coro::CancelScope& scope) -> coro::Task<void> {
                scope.cancel();
                try {
                    co_await coro::sleep_for(1s);

                } catch (const coro::Cancelled&) {
                    cancelled = true;

                    throw;
                }
                co_return;
            });
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(cancelled);
    EXPECT_EQ(clock.now(), start);  // the cancelled sleep never armed a timer
}

TEST(Sleep, sleep_for_ZeroDelay_DoesNotAdvanceClock) {
    bool slept = false;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    const auto start = clock.now();

    auto task = [&slept]() -> coro::Task<void> {
        co_await coro::sleep_for(0ms);
        slept = true;
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(slept);
    EXPECT_EQ(clock.now(), start);
}

TEST(Sleep, sleep_for_SequentialDelays_WakesInOrderAndSumsElapsed) {
    std::vector<int> order;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    const auto start = clock.now();

    auto task = [&order]() -> coro::Task<void> {
        co_await coro::sleep_for(100ms);
        order.push_back(1);
        co_await coro::sleep_for(50ms);
        order.push_back(2);
        co_return;
    };

    coro::run(loop, task());
    EXPECT_EQ(order, (std::vector<int>{1, 2}));
    EXPECT_EQ(clock.now() - start, 150ms);
}

TEST(Sleep, sleep_until_AbsoluteDeadline_WakesAtDeadline) {
    coro::ManualClock clock;
    coro::Loop loop{clock};
    const auto target = clock.now() + 25ms;
    bool reached = false;

    auto task = [&reached, &clock, target]() -> coro::Task<void> {
        co_await coro::sleep_until(target);
        reached = clock.now() >= target;
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(reached);
    EXPECT_GE(clock.now(), target);
}

// ---------------------------------------------------------------------------
// loop scheduling fairness
// ---------------------------------------------------------------------------

TEST(CancelScope, with_timeout_BusyReadyQueue_TimerStillFires) {
    // Advance time with a ready chain still live. Even a runtime that starves
    // timers drains this finite chain, then fails the mid-churn assertion.
    coro::ManualClock clock;
    coro::Loop loop(clock);
    constexpr int churn_steps = 1000;
    constexpr int advance_after = 10;
    int churned = 0;
    int churned_when_timed_out = -1;
    bool timed_out = false;

    auto churn = [&]() -> coro::Task<void> {
        for (int i = 0; i < churn_steps; ++i) {
            co_await coro::checkpoint();
            ++churned;
            if (churned == advance_after) {
                clock.advance(1ms);
            }
        }
        co_return;
    };

    auto task = [&]() -> coro::Task<void> {
        co_await coro::with_nursery(
            [&](coro::Nursery& group) -> coro::Task<void> {
                const auto outcome = co_await coro::with_timeout(1ms, [&]() -> coro::Task<void> {
                    // The timeout is armed before the ready chain starts.
                    group.spawn(churn());
                    co_await coro::sleep_for(10s);
                    co_return;
                });
                timed_out = outcome.timed_out;
                churned_when_timed_out = churned;
                group.cancel();
                co_return;
            },
            coro::NurseryPolicy::SUPERVISOR);
        co_return;
    };

    coro::run(loop, task());
    EXPECT_TRUE(timed_out);
    // The timer fired mid-churn, not after the ready queue finally drained.
    EXPECT_GE(churned_when_timed_out, advance_after);
    EXPECT_LT(churned_when_timed_out, churn_steps);
}

TEST(CancelScope, Cancelled_IsControlExceptionOutsideStdException) {
    EXPECT_FALSE((std::is_base_of_v<std::exception, coro::Cancelled>) );
    EXPECT_FALSE((std::is_default_constructible_v<coro::Cancelled>) );
}

TEST(CancelScope, Cancellation_RemainsStickyAfterItIsCaught) {
    coro::ManualClock clock;
    coro::Loop loop{clock};
    int throws = 0;
    bool completed = true;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto outcome = co_await coro::with_cancel_scope([&](coro::CancelScope& scope) -> coro::Task<void> {
            scope.cancel();
            for (int i = 0; i < 3; ++i) {
                try {
                    co_await coro::checkpoint();
                } catch (const coro::Cancelled&) {
                    ++throws;
                }
            }
        });
        completed = outcome.completed;
    }());
    EXPECT_EQ(throws, 3);
    EXPECT_FALSE(completed);
}

TEST(CancelScope, LocalAndAncestorCancel_OnlyAncestorAbsorbs) {
    bool inner_returned = false;
    bool outer_cancelled = false;
    coro::run([&]() -> coro::Task<void> {
        const auto outcome = co_await coro::with_cancel_scope([&](coro::CancelScope& outer) -> coro::Task<void> {
            co_await coro::with_cancel_scope([&](coro::CancelScope& inner) -> coro::Task<void> {
                inner.cancel();
                outer.cancel();
                co_await coro::checkpoint();
            });
            inner_returned = true;
        });
        outer_cancelled = outcome.cancelled && !outcome.completed;
    }());
    EXPECT_FALSE(inner_returned);
    EXPECT_TRUE(outer_cancelled);
}

TEST(CancelScope, LocalExceptionCaughtBeforeAncestorCancel_IsReattributedAtExit) {
    bool inner_returned = false;
    coro::run([&]() -> coro::Task<void> {
        const auto outcome = co_await coro::with_cancel_scope([&](coro::CancelScope& outer) -> coro::Task<void> {
            co_await coro::with_cancel_scope([&](coro::CancelScope& inner) -> coro::Task<void> {
                inner.cancel();
                try {
                    co_await coro::checkpoint();
                } catch (const coro::Cancelled&) {
                    outer.cancel();
                    throw;
                }
            });
            inner_returned = true;
        });
        EXPECT_TRUE(outcome.cancelled);
    }());
    EXPECT_FALSE(inner_returned);
}

TEST(Offload, AlreadyCancelled_DoesNotStartWorker) {
    std::atomic<bool> started{false};
    coro::run([&]() -> coro::Task<void> {
        const auto outcome = co_await coro::with_cancel_scope([&](coro::CancelScope& scope) -> coro::Task<void> {
            scope.cancel();
            co_await coro::offload([&] { started.store(true); });
        });
        EXPECT_FALSE(outcome.completed);
    }());
    EXPECT_FALSE(started.load());
}

struct ConstructOnly {
    explicit ConstructOnly(int number) : value(number) {}

    ConstructOnly(ConstructOnly&&) = default;
    ConstructOnly& operator=(ConstructOnly&&) = delete;
    ConstructOnly(const ConstructOnly&) = delete;
    ConstructOnly& operator=(const ConstructOnly&) = delete;
    int value;
};

coro::Task<ConstructOnly> construct_only_result() {
    co_return ConstructOnly{42};
}

TEST(CancelScope, Combinators_AllowMoveConstructibleNonassignableResults) {
    coro::ManualClock clock;
    coro::Loop loop{clock};
    auto root = [&]() -> coro::Task<void> {
        auto timed = co_await coro::with_timeout(1s, construct_only_result);
        EXPECT_TRUE(timed.has_value());
        if (timed.has_value()) {
            EXPECT_EQ(timed->value, 42);
        }
        auto deadline = co_await coro::with_deadline(clock.now() + 1s, construct_only_result);
        EXPECT_TRUE(deadline.has_value());
        if (deadline.has_value()) {
            EXPECT_EQ(deadline->value, 42);
        }
        auto explicit_scope =
            co_await coro::with_cancel_scope([](coro::CancelScope&) { return construct_only_result(); });
        EXPECT_TRUE(explicit_scope.has_value());
        if (explicit_scope.has_value()) {
            EXPECT_EQ(explicit_scope->value, 42);
        }
        auto shield = co_await coro::non_cancellable([](coro::CancelScope&) { return construct_only_result(); });
        EXPECT_TRUE(shield.has_value());
        if (shield.has_value()) {
            EXPECT_EQ(shield->value, 42);
        }
    };
    coro::run(loop, root());
}

TEST(CoroTime, SaturatingArithmetic_HandlesBothRepresentationLimits) {
    using coro::Duration;
    using coro::TimePoint;
    using coro::detail::saturated_deadline;
    using coro::detail::saturated_difference;
    static_assert(saturated_deadline(TimePoint::max(), Duration{1}) == TimePoint::max());
    static_assert(saturated_deadline(TimePoint::min(), Duration{-1}) == TimePoint::min());
    static_assert(saturated_difference(TimePoint::max(), TimePoint::min()) == Duration::max());
    static_assert(saturated_difference(TimePoint::min(), TimePoint::max()) == Duration::min());
    EXPECT_EQ(saturated_deadline(TimePoint{Duration{1}}, Duration::max()), TimePoint::max());
    EXPECT_EQ(saturated_deadline(TimePoint{Duration{-1}}, Duration::min()), TimePoint::min());
    EXPECT_EQ(saturated_deadline(TimePoint{Duration{10}}, Duration{-5}), TimePoint{Duration{5}});
    EXPECT_EQ(saturated_difference(TimePoint{Duration{5}}, TimePoint{Duration{10}}), Duration{-5});
    EXPECT_EQ(saturated_deadline(TimePoint::min(), Duration::max()), TimePoint{Duration{-1}});
    EXPECT_EQ(saturated_deadline(TimePoint::max(), Duration::min()), TimePoint{Duration{-1}});
}

TEST(Sleep, ExtremeDurations_SaturateAndPreserveAlreadyDueYield) {
    {
        coro::ManualClock clock{coro::TimePoint{coro::Duration{1}}};
        coro::Loop loop{clock};
        auto root = []() -> coro::Task<void> { co_await coro::sleep_for(coro::Duration::max()); };
        coro::run(loop, root());
        EXPECT_EQ(clock.now(), coro::TimePoint::max());
    }
    {
        const auto start = coro::TimePoint::min() + coro::Duration{1};
        coro::ManualClock clock{start};
        coro::Loop loop{clock};
        auto root = []() -> coro::Task<void> { co_await coro::sleep_for(coro::Duration::min()); };
        coro::run(loop, root());
        EXPECT_EQ(clock.now(), start);
    }
}

TEST(CancelScope, MaximumTimeout_DoesNotWrapIntoAnExpiredDeadline) {
    coro::ManualClock clock{coro::TimePoint{coro::Duration{1}}};
    coro::Loop loop{clock};
    auto root = []() -> coro::Task<void> {
        auto outcome = co_await coro::with_timeout(coro::Duration::max(), []() -> coro::Task<int> {
            co_await coro::sleep_for(coro::Duration{1});
            co_return 42;
        });
        EXPECT_FALSE(outcome.timed_out);
        EXPECT_TRUE(outcome.has_value());
        if (outcome.has_value()) {
            EXPECT_EQ(*outcome, 42);
        }
    };
    coro::run(loop, root());
    EXPECT_EQ(clock.now().time_since_epoch(), coro::Duration{2});
}

TEST(CancelScope, AlreadyDueTimeoutsAndExtremePastDeadline_ExpireWithoutAdvancingClock) {
    for (const auto timeout : {coro::Duration::zero(), coro::Duration{-1}, coro::Duration::min()}) {
        coro::ManualClock clock{coro::TimePoint{coro::Duration{1}}};
        coro::Loop loop{clock};
        auto root = [timeout]() -> coro::Task<void> {
            const auto outcome =
                co_await coro::with_timeout(timeout, []() -> coro::Task<void> { co_await coro::checkpoint(); });
            EXPECT_TRUE(outcome.timed_out);
            EXPECT_FALSE(outcome.completed);
        };
        coro::run(loop, root());
        EXPECT_EQ(clock.now().time_since_epoch(), coro::Duration{1});
    }
    coro::ManualClock clock{coro::TimePoint{coro::Duration{1}}};
    coro::Loop loop{clock};
    loop.set_trace_sink([](void*, std::string_view, const std::source_location&) noexcept {}, nullptr);
    auto root = []() -> coro::Task<void> {
        const auto outcome = co_await coro::with_deadline(coro::TimePoint::min(),
                                                          []() -> coro::Task<void> { co_await coro::checkpoint(); });
        EXPECT_TRUE(outcome.timed_out);
        EXPECT_FALSE(outcome.completed);
    };
    coro::run(loop, root());
    EXPECT_EQ(clock.now().time_since_epoch(), coro::Duration{1});
}

TEST(Sleep, ExtremeAbsoluteDeadline_TraceDistanceDoesNotOverflow) {
    coro::ManualClock clock{coro::TimePoint::min()};
    coro::Loop loop{clock};
    loop.set_trace_sink([](void*, std::string_view, const std::source_location&) noexcept {}, nullptr);
    auto root = []() -> coro::Task<void> { co_await coro::sleep_until(coro::TimePoint::max()); };
    coro::run(loop, root());
    EXPECT_EQ(clock.now(), coro::TimePoint::max());
}

TEST(Cancellation, sleep_ReusedAfterCancellation_RearmsRelativeTimer) {
    coro::ManualClock clock;
    coro::Loop loop{clock};
    auto root = [&]() -> coro::Task<void> {
        const auto operation = coro::sleep_for(10ms);
        auto outcome = co_await coro::with_timeout(1ms, [&]() -> coro::Task<void> { co_await operation; });
        EXPECT_TRUE(outcome.timed_out);
        co_await operation;
        co_await operation;
        EXPECT_EQ(clock.now(), coro::TimePoint{} + 21ms);
        outcome = co_await coro::with_timeout(1ms, [&]() -> coro::Task<void> { co_await operation; });
        EXPECT_TRUE(outcome.timed_out);
    };
    coro::run(loop, root());
}

}  // namespace

TEST(CancelScope, DeadlineScope_ManualCancellation_PropagatesWithoutEmptyOutcome) {
    for (const bool absolute : {false, true}) {
        for (const bool checkpoint : {false, true}) {
            coro::ManualClock clock;
            coro::Loop loop{clock};
            auto body = [checkpoint]() -> coro::Task<int> {
                (co_await coro::current_scope()).cancel();
                if (checkpoint)
                    co_await coro::checkpoint();
                co_return 42;
            };
            auto bounded = [&]() -> coro::Task<void> {
                if (absolute) {
                    [[maybe_unused]] auto outcome = co_await coro::with_deadline(clock.now() + 1s, body);
                } else {
                    [[maybe_unused]] auto outcome = co_await coro::with_timeout(1s, body);
                }
            };
            EXPECT_THROW(coro::run(loop, bounded()), coro::Cancelled);
        }
    }
}

TEST(CancelScope, DeadlineScope_ManualCancelBeforeSlowCleanup_DoesNotBecomeTimeout) {
    coro::ManualClock clock;
    coro::Loop loop{clock};
    auto task = []() -> coro::Task<void> {
        [[maybe_unused]] auto outcome = co_await coro::with_timeout(10ms, []() -> coro::Task<void> {
            (co_await coro::current_scope()).cancel();
            [[maybe_unused]] auto cleanup = co_await coro::non_cancellable(
                [](coro::CancelScope&) -> coro::Task<void> { co_await coro::sleep_for(20ms); });
        });
    };
    EXPECT_THROW(coro::run(loop, task()), coro::Cancelled);
}

TEST(CancelScope, DeadlineScope_ManualCancelInsideOuterScopes_PropagatesCleanlyAndUpgradesOnOuterCancel) {
    // Uncancelled outer with_cancel_scope and with_nursery must not absorb the
    // detached manual cancellation from an inner deadline scope.
    {
        coro::ManualClock clock;
        coro::Loop loop{clock};
        auto task = []() -> coro::Task<void> {
            [[maybe_unused]] auto outer = co_await coro::with_cancel_scope([](coro::CancelScope&) -> coro::Task<void> {
                co_await coro::with_nursery([](coro::Nursery&) -> coro::Task<void> {
                    [[maybe_unused]] auto timed = co_await coro::with_timeout(1s, []() -> coro::Task<void> {
                        (co_await coro::current_scope()).cancel();
                        co_await coro::checkpoint();
                    });
                });
            });
        };
        EXPECT_THROW(coro::run(loop, task()), coro::Cancelled);
    }

    // If the outer cancel scope is also cancelled while unwinding, cancellation
    // upgrades to the live outer scope and is absorbed there.
    {
        coro::ManualClock clock;
        coro::Loop loop{clock};
        bool outer_cancelled = false;
        bool outer_completed = true;
        auto task = [&]() -> coro::Task<void> {
            const auto outer = co_await coro::with_cancel_scope([](coro::CancelScope& outer_scope) -> coro::Task<void> {
                [[maybe_unused]] auto timed = co_await coro::with_timeout(1s, [&outer_scope]() -> coro::Task<void> {
                    (co_await coro::current_scope()).cancel();
                    outer_scope.cancel();
                    co_await coro::checkpoint();
                });
            });
            outer_cancelled = outer.cancelled;
            outer_completed = outer.completed;
        };
        EXPECT_NO_THROW(coro::run(loop, task()));
        EXPECT_TRUE(outer_cancelled);
        EXPECT_FALSE(outer_completed);
    }

    // Explicit throw from an outer scope inside non_cancellable still reaches and
    // is absorbed by that outer scope.
    {
        coro::ManualClock clock;
        coro::Loop loop{clock};
        bool outer_cancelled = false;
        auto task = [&]() -> coro::Task<void> {
            const auto outer = co_await coro::with_cancel_scope([](coro::CancelScope& outer_scope) -> coro::Task<void> {
                outer_scope.cancel();
                [[maybe_unused]] auto shield =
                    co_await coro::non_cancellable([&outer_scope](coro::CancelScope&) -> coro::Task<void> {
                        outer_scope.throw_if_cancelled();
                        co_return;
                    });
            });
            outer_cancelled = outer.cancelled;
        };
        EXPECT_NO_THROW(coro::run(loop, task()));
        EXPECT_TRUE(outer_cancelled);
    }
}

TEST(CancelScope, with_timeout_TaskOverload_CompletesAndTimesOut) {
    coro::ManualClock clock;
    coro::Loop loop{clock};

    auto fast_value = []() -> coro::Task<int> {
        co_await coro::sleep_for(5ms);
        co_return 42;
    };
    auto slow_void = []() -> coro::Task<void> { co_await coro::sleep_for(5s); };

    auto root = [&]() -> coro::Task<void> {
        const auto ok = co_await coro::with_timeout(100ms, fast_value());
        EXPECT_FALSE(ok.timed_out);
        EXPECT_TRUE(ok.has_value());
        if (ok.has_value()) {
            EXPECT_EQ(*ok, 42);
        }

        const auto expired = co_await coro::with_timeout(20ms, slow_void());
        EXPECT_TRUE(expired.timed_out);
        EXPECT_FALSE(expired.completed);
    };

    coro::run(loop, root());
    EXPECT_EQ(clock.now(), coro::TimePoint{25ms});
}

TEST(CancelScope, with_deadline_TaskOverload_CompletesAndTimesOut) {
    coro::ManualClock clock;
    coro::Loop loop{clock};

    auto fast_value = []() -> coro::Task<int> {
        co_await coro::sleep_for(10ms);
        co_return 7;
    };
    auto slow_value = []() -> coro::Task<int> {
        co_await coro::sleep_for(5s);
        co_return 9;
    };

    auto root = [&]() -> coro::Task<void> {
        const auto ok = co_await coro::with_deadline(coro::TimePoint{50ms}, fast_value());
        EXPECT_FALSE(ok.timed_out);
        EXPECT_TRUE(ok.has_value());
        if (ok.has_value()) {
            EXPECT_EQ(*ok, 7);
        }

        const auto expired = co_await coro::with_deadline(coro::TimePoint{100ms}, slow_value());
        EXPECT_TRUE(expired.timed_out);
        EXPECT_FALSE(expired.has_value());
    };

    coro::run(loop, root());
    EXPECT_EQ(clock.now(), coro::TimePoint{100ms});
}

TEST(CancelSlot, CancelsInFlightAndPreLatchedWork) {
    coro::ManualClock clock;
    coro::Loop loop{clock};

    // In-flight cancel through CancelSlot::cancel().
    {
        coro::CancelSlot slot;
        bool was_bound = false;
        bool cancelled = false;
        auto trigger_cancel = [](bool& observed_bound, coro::CancelSlot& target) -> coro::Task<void> {
            co_await coro::sleep_for(10ms);
            observed_bound = target.bound();
            target.cancel();
        };
        auto slow_sleep = []() -> coro::Task<void> { co_await coro::sleep_for(5s); };
        auto root = [&]() -> coro::Task<void> {
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(trigger_cancel(was_bound, slot));
                const auto outcome = co_await slot.run(slow_sleep());
                cancelled = outcome.cancelled;
            });
        };
        coro::run(loop, root());
        EXPECT_TRUE(was_bound);
        EXPECT_FALSE(slot.bound());
        EXPECT_TRUE(slot.cancelled());
        EXPECT_TRUE(cancelled);
        EXPECT_EQ(clock.now(), coro::TimePoint{10ms});
    }

    // Pre-latched cancel prevents the body from awaiting.
    {
        coro::CancelSlot slot;
        slot.mark_cancelled();
        bool started = false;
        auto work = [&]() -> coro::Task<int> {
            started = true;
            co_await coro::sleep_for(1s);
            co_return 1;
        };
        const auto outcome = coro::run(loop, slot.run(work()));
        EXPECT_TRUE(outcome.cancelled);
        EXPECT_FALSE(started);
        EXPECT_FALSE(slot.bound());
    }
}

TEST(BoundedRace, RespectsConcurrencyCapAndStopsOnWinner) {
    coro::ManualClock clock;
    coro::Loop loop{clock};

    std::size_t in_flight = 0;
    std::size_t max_in_flight = 0;
    std::size_t cancelled_count = 0;
    std::size_t winner = 999;

    const std::array<coro::Duration, 5> delays{50ms, 10ms, 20ms, 5ms, 100ms};
    auto make_task = [&](const std::size_t index) -> coro::Task<std::size_t> {
        ++in_flight;
        max_in_flight = std::max(max_in_flight, in_flight);
        struct Guard {
            std::size_t& count;
            ~Guard() noexcept { --count; }
        } guard{in_flight};
        try {
            co_await coro::sleep_for(delays[index]);
            co_return index;
        } catch (const coro::Cancelled&) {
            ++cancelled_count;
            throw;
        }
    };

    // Concurrency cap 2: indices 0 (50ms) and 1 (10ms) start first.
    // Index 1 finishes at 10ms (not winner -> launches index 2 (20ms)).
    // Index 2 finishes at 30ms (winner! cancels index 0, never launches 3 or 4).
    coro::run(loop,
              coro::run_bounded_race<std::size_t>(delays.size(), 2, make_task, [&](const std::size_t index) -> bool {
                  if (index == 2) {
                      winner = index;
                      return true;
                  }
                  return false;
              }));

    EXPECT_EQ(max_in_flight, 2U);
    EXPECT_EQ(winner, 2U);
    EXPECT_EQ(cancelled_count, 1U);
    EXPECT_EQ(in_flight, 0U);
    EXPECT_EQ(clock.now(), coro::TimePoint{30ms});
}

TEST(CancelSlot, CallableOverload_UnbindsOnPreLatchSyncThrowAndAncestorCancel) {
    coro::ManualClock clock;
    coro::Loop loop{clock};

    // Pre-latched callable overload receives an already-cancelled scope and absorbs it.
    {
        coro::CancelSlot slot;
        slot.mark_cancelled();
        bool observed_bound = false;
        bool observed_cancelled = false;
        const auto outcome = coro::run(loop, slot.run([&](coro::CancelScope& scope) -> coro::Task<int> {
            observed_bound = slot.bound();
            observed_cancelled = scope.cancelled();
            scope.throw_if_cancelled();
            co_return 42;
        }));
        EXPECT_TRUE(observed_bound);
        EXPECT_TRUE(observed_cancelled);
        EXPECT_TRUE(outcome.cancelled);
        EXPECT_FALSE(outcome.has_value());
        EXPECT_FALSE(slot.bound());
    }

    // Synchronous factory failure propagates and unbinds the slot.
    {
        coro::CancelSlot slot;
        bool observed_bound = false;
        auto throwing_factory = [&](coro::CancelScope&) -> coro::Task<int> {
            observed_bound = slot.bound();
            throw std::runtime_error("sync factory failure");
        };
        EXPECT_THROW(
            { [[maybe_unused]] const auto ignored = coro::run(loop, slot.run(throwing_factory)); }, std::runtime_error);
        EXPECT_TRUE(observed_bound);
        EXPECT_FALSE(slot.bound());
    }

    // Ancestor cancellation propagates through CancelSlot::run and unbinds the slot.
    {
        coro::CancelSlot slot;
        bool observed_bound = false;
        bool ancestor_cancelled = false;
        auto outer = [&]() -> coro::Task<void> {
            const auto outer_outcome = co_await coro::with_timeout(15ms, [&]() -> coro::Task<void> {
                try {
                    [[maybe_unused]] const auto inner = co_await slot.run([&](coro::CancelScope&) -> coro::Task<void> {
                        observed_bound = slot.bound();
                        co_await coro::sleep_for(5s);
                    });
                } catch (const coro::Cancelled&) {
                    ancestor_cancelled = true;
                    throw;
                }
            });
            EXPECT_TRUE(outer_outcome.timed_out);
        };
        coro::run(loop, outer());
        EXPECT_TRUE(observed_bound);
        EXPECT_TRUE(ancestor_cancelled);
        EXPECT_FALSE(slot.bound());
    }
}

TEST(BoundedRace, PropagatesAncestorCancellationAndChildDefect) {
    coro::ManualClock clock;
    coro::Loop loop{clock};

    // Ancestor cancellation propagates out of run_bounded_race after draining children.
    {
        std::size_t in_flight = 0;
        std::size_t cancelled_count = 0;
        bool race_cancelled = false;

        auto make_task = [&](const std::size_t index) -> coro::Task<std::size_t> {
            ++in_flight;
            struct Guard {
                std::size_t& count;
                ~Guard() noexcept { --count; }
            } guard{in_flight};
            try {
                co_await coro::sleep_for(5s);
                co_return index;
            } catch (const coro::Cancelled&) {
                ++cancelled_count;
                throw;
            }
        };

        auto outer = [&]() -> coro::Task<void> {
            const auto outcome = co_await coro::with_timeout(20ms, [&]() -> coro::Task<void> {
                try {
                    co_await coro::run_bounded_race<std::size_t>(4, 2, make_task, [](std::size_t) { return false; });
                } catch (const coro::Cancelled&) {
                    race_cancelled = true;
                    throw;
                }
            });
            EXPECT_TRUE(outcome.timed_out);
        };
        coro::run(loop, outer());
        EXPECT_TRUE(race_cancelled);
        EXPECT_EQ(cancelled_count, 2U);
        EXPECT_EQ(in_flight, 0U);
    }

    // Child defect cancels remaining siblings and propagates out of run_bounded_race.
    {
        std::size_t in_flight = 0;
        std::size_t cancelled_count = 0;

        auto make_task = [&](const std::size_t index) -> coro::Task<std::size_t> {
            ++in_flight;
            struct Guard {
                std::size_t& count;
                ~Guard() noexcept { --count; }
            } guard{in_flight};
            if (index == 0) {
                co_await coro::sleep_for(10ms);
                throw std::runtime_error("race child defect");
            }
            try {
                co_await coro::sleep_for(5s);
                co_return index;
            } catch (const coro::Cancelled&) {
                ++cancelled_count;
                throw;
            }
        };

        EXPECT_THROW(
            coro::run(loop, coro::run_bounded_race<std::size_t>(3, 2, make_task, [](std::size_t) { return false; })),
            std::runtime_error);
        EXPECT_EQ(cancelled_count, 1U);
        EXPECT_EQ(in_flight, 0U);
    }
}
