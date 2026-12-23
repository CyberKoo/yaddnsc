// Unit tests for the process-level logging guard and the run policy assembled
// by src/composition/. Real configuration, signal and plugin paths stay in
// test/component/cli_test.cpp.

#include <chrono>
#include <cstdlib>
#include <optional>

#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include "application/services.h"
#include "application/tasks/main_loop.h"
#include "composition/daemon/run.h"
#include "composition/shared/assembly.h"
#include "composition/shared/process_logging.hpp"

namespace {

class LogLevelBaseline {
public:
    explicit LogLevelBaseline(const spdlog::level::level_enum level) : previous_(spdlog::get_level()) {
        spdlog::set_level(level);
    }

    ~LogLevelBaseline() { spdlog::set_level(previous_); }

    LogLevelBaseline(const LogLevelBaseline&) = delete;
    LogLevelBaseline& operator=(const LogLevelBaseline&) = delete;

private:
    spdlog::level::level_enum previous_;
};

}  // namespace

TEST(LogLevelScope, ExplicitLevelIsAppliedAndRestored) {
    const LogLevelBaseline baseline{spdlog::level::info};
    {
        const Composition::LogLevelScope scope{spdlog::level::warn};
        EXPECT_EQ(spdlog::get_level(), spdlog::level::warn);
    }
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
}

TEST(LogLevelScope, DebugAndTraceEnableDebugFlush) {
    const auto previous_flush = spdlog::default_logger()->flush_level();
    for (const auto level : {spdlog::level::debug, spdlog::level::trace}) {
        const LogLevelBaseline baseline{spdlog::level::info};
        {
            const Composition::LogLevelScope scope{level};
            EXPECT_EQ(spdlog::get_level(), level);
            EXPECT_EQ(spdlog::default_logger()->flush_level(), spdlog::level::debug);
        }
        EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
        EXPECT_EQ(spdlog::default_logger()->flush_level(), previous_flush);
    }
}

TEST(LogLevelScope, ErrorLevelDoesNotEnableDebugFlush) {
    const auto previous_flush = spdlog::default_logger()->flush_level();
    const LogLevelBaseline baseline{spdlog::level::info};
    {
        const Composition::LogLevelScope scope{spdlog::level::err};
        EXPECT_EQ(spdlog::get_level(), spdlog::level::err);
        EXPECT_EQ(spdlog::default_logger()->flush_level(), previous_flush);
    }
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
}

TEST(LogLevelScope, OffSilencesOnlyTheCurrentScope) {
    const LogLevelBaseline baseline{spdlog::level::info};
    {
        const Composition::LogLevelScope scope{spdlog::level::off};
        EXPECT_EQ(spdlog::get_level(), spdlog::level::off);
    }
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
}

TEST(LogLevelScope, NoRequestedLevelLeavesThePipelineAlone) {
    const LogLevelBaseline baseline{spdlog::level::info};
    {
        const Composition::LogLevelScope scope{std::nullopt};
        EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
    }
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
}

TEST(DaemonProcess, ValidationBudgetMatchesTheRunPathPolicy) {
    EXPECT_EQ(Composition::internal::UPDATE_POLICY.driver_validation_budget, std::chrono::milliseconds(5000));
    EXPECT_EQ(Composition::internal::UPDATE_POLICY.driver_validation_budget,
              Composition::internal::CONFIG_VALIDATION_BUDGET);
}

TEST(DaemonProcess, UpdatePolicyKeepsTheLibraryDefaultsOutsideTheValidationBudget) {
    const app::UpdatePolicy defaults;
    EXPECT_EQ(Composition::internal::UPDATE_POLICY.update_budget, defaults.update_budget);
    EXPECT_EQ(Composition::internal::UPDATE_POLICY.dns_read_budget, defaults.dns_read_budget);
    EXPECT_EQ(Composition::internal::UPDATE_POLICY.ip_source_budget, defaults.ip_source_budget);
    EXPECT_EQ(Composition::internal::UPDATE_POLICY.driver_validation_budget,
              Composition::internal::CONFIG_VALIDATION_BUDGET);
}

TEST(DaemonProcess, OnlyGracefulShutdownExitsZero) {
    EXPECT_EQ(Daemon::internal::run_exit_code(app::MainLoopOutcome::GracefulShutdown), EXIT_SUCCESS);
    EXPECT_EQ(Daemon::internal::run_exit_code(app::MainLoopOutcome::ConfigurationRejected), EXIT_FAILURE);
    EXPECT_EQ(Daemon::internal::run_exit_code(app::MainLoopOutcome::UpdateTasksEnded), EXIT_FAILURE);
}

TEST(DaemonProcess, EveryNonShutdownOutcomeFailsTheProcess) {
    for (const auto outcome : {app::MainLoopOutcome::ConfigurationRejected, app::MainLoopOutcome::UpdateTasksEnded}) {
        SCOPED_TRACE(static_cast<int>(outcome));
        EXPECT_NE(Daemon::internal::run_exit_code(outcome), EXIT_SUCCESS);
    }
}
