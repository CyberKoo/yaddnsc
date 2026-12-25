#include "infrastructure/plugin/detail/cycle_runner.h"

#include <chrono>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "coro/loop.h"
#include "coro/notification.hpp"
#include "coro/run.hpp"
#include "coro/scope.hpp"
#include "coro/with_nursery.hpp"
#include "domain/error/error.h"
#include "infrastructure/plugin/detail/driver_session.h"
#include "mocks/allocation_fault.h"

namespace {
using namespace std::chrono_literals;

thread_local int allocations_before_failure = -1;

void allocation_hook(std::size_t /*size*/) {
    if (allocations_before_failure == 0) {
        allocations_before_failure = -1;
        throw std::bad_alloc{};
    }
    if (allocations_before_failure > 0) {
        --allocations_before_failure;
    }
}

class FailNextAllocation {
public:
    explicit FailNextAllocation(const int count = 0) noexcept { allocations_before_failure = count; }

    FailNextAllocation(const FailNextAllocation&) = delete;
    FailNextAllocation& operator=(const FailNextAllocation&) = delete;

    ~FailNextAllocation() noexcept { allocations_before_failure = -1; }
};

[[maybe_unused]] const bool allocation_hook_armed = [] {
    test::set_allocation_fault_hook(&allocation_hook);
    return true;
}();

struct SessionState {
    enum class Mode { SUCCESS, PLUGIN_CANCEL, DEFECT, WAIT_FOR_CANCEL, WAIT_FOR_CANCEL_DEFECT };

    Mode mode{Mode::SUCCESS};
    coro::Notification cancel_seen;
    int run_calls{0};
    int cancel_calls{0};
    bool run_completed{false};
};

class FakeSession final : public plugin::DriverSession {
public:
    explicit FakeSession(std::shared_ptr<SessionState> state) : state_(std::move(state)) {}

    [[nodiscard]] coro::Task<plugin::DriverSessionOutcome> run() override {
        ++state_->run_calls;

        struct CompleteGuard {
            SessionState& state;

            ~CompleteGuard() noexcept { state.run_completed = true; }
        } guard{*state_};

        if (state_->mode == SessionState::Mode::DEFECT) {
            throw std::runtime_error("session defect");
        }
        if (state_->mode == SessionState::Mode::WAIT_FOR_CANCEL ||
            state_->mode == SessionState::Mode::WAIT_FOR_CANCEL_DEFECT) {
            co_await state_->cancel_seen.wait();
        }
        if (state_->mode == SessionState::Mode::WAIT_FOR_CANCEL_DEFECT) {
            throw std::runtime_error("abandoned session defect");
        }
        co_return plugin::DriverSessionOutcome{{}, state_->mode == SessionState::Mode::PLUGIN_CANCEL};
    }

    void request_cancel() noexcept override {
        ++state_->cancel_calls;
        state_->cancel_seen.notify();
    }

private:
    std::shared_ptr<SessionState> state_;
};

std::unique_ptr<plugin::DriverSession> make_session(const std::shared_ptr<SessionState>& state) {
    return std::make_unique<FakeSession>(state);
}

coro::Task<plugin::DriverSessionOutcome> run_cycle(const std::shared_ptr<SessionState>& state, coro::Nursery& root) {
    auto& scope = co_await coro::current_scope();
    plugin::CycleRunner runner{scope, make_session(state), coro::nursery_token(root)};
    co_await runner.wait_ready();
    co_return runner.take_result();
}

TEST(CycleRunnerTest, ResultIsPublishedOnlyAfterRunCompletes) {
    const auto state = std::make_shared<SessionState>();
    coro::Loop loop;
    coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                  const auto outcome = co_await run_cycle(state, root);
                  EXPECT_FALSE(outcome.plugin_cancelled);
                  EXPECT_TRUE(outcome.result.has_value());
                  EXPECT_TRUE(state->run_completed);
              }));
    EXPECT_EQ(state->run_calls, 1);
}

TEST(CycleRunnerTest, PluginCancellationIsReportedInOutcome) {
    const auto state = std::make_shared<SessionState>();
    state->mode = SessionState::Mode::PLUGIN_CANCEL;
    coro::Loop loop;
    coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                  const auto outcome = co_await run_cycle(state, root);
                  EXPECT_TRUE(outcome.plugin_cancelled);
              }));
    EXPECT_TRUE(state->run_completed);
}

TEST(CycleRunnerTest, TakeResultCanBeConsumedOnlyOnce) {
    const auto state = std::make_shared<SessionState>();
    coro::Loop loop;
    coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                  auto& scope = co_await coro::current_scope();
                  plugin::CycleRunner runner{scope, make_session(state), coro::nursery_token(root)};
                  co_await runner.wait_ready();
                  const auto first = runner.take_result();
                  EXPECT_TRUE(first.result.has_value());
                  EXPECT_THROW([[maybe_unused]] const auto second = runner.take_result(), std::logic_error);
              }));
}

TEST(CycleRunnerTest, ActiveCallerReceivesDefectAfterRunCompletes) {
    const auto state = std::make_shared<SessionState>();
    state->mode = SessionState::Mode::DEFECT;
    coro::Loop loop;
    coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                  try {
                      [[maybe_unused]] const auto outcome = co_await run_cycle(state, root);
                      ADD_FAILURE() << "the session defect should escape";
                  } catch (const std::runtime_error& error) {
                      EXPECT_STREQ(error.what(), "session defect");
                  }
                  EXPECT_TRUE(state->run_completed);
              }));
}

TEST(CycleRunnerTest, CallerCancellationStillRunsCancelAndRetiresSession) {
    const auto state = std::make_shared<SessionState>();
    state->mode = SessionState::Mode::WAIT_FOR_CANCEL;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                  const auto outcome = co_await coro::with_timeout(5ms, [&] { return run_cycle(state, root); });
                  EXPECT_TRUE(outcome.timed_out);
              }));
    EXPECT_EQ(state->run_calls, 1);
    EXPECT_EQ(state->cancel_calls, 1);
    EXPECT_TRUE(state->run_completed);
}

TEST(CycleRunnerTest, AbandonedCallerLeavesDefectForRootBoundary) {
    const auto state = std::make_shared<SessionState>();
    state->mode = SessionState::Mode::WAIT_FOR_CANCEL_DEFECT;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    bool observed = false;
    try {
        coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                      const auto outcome = co_await coro::with_timeout(5ms, [&] { return run_cycle(state, root); });
                      EXPECT_TRUE(outcome.timed_out);
                  }));
    } catch (const std::runtime_error& error) {
        observed = true;
        EXPECT_STREQ(error.what(), "abandoned session defect");
    }
    EXPECT_TRUE(observed);
    EXPECT_EQ(state->cancel_calls, 1);
    EXPECT_TRUE(state->run_completed);
}

TEST(CycleRunnerTest, PreProtocolAllocationFailurePropagatesCleanly) {
    const auto state = std::make_shared<SessionState>();
    coro::Loop loop;
    bool caught = false;
    try {
        coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                      auto& scope = co_await coro::current_scope();
                      plugin::CycleRunner runner{scope, make_session(state), coro::nursery_token(root)};
                      const FailNextAllocation failure{2};
                      co_await runner.wait_ready();
                      [[maybe_unused]] const auto outcome = runner.take_result();
                  }));
    } catch (const std::bad_alloc&) {
        caught = true;
    }
    EXPECT_TRUE(caught);
    EXPECT_EQ(state->run_calls, 0);
    EXPECT_EQ(state->cancel_calls, 0);
    EXPECT_FALSE(state->run_completed);
}

}  // namespace
