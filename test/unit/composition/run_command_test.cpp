// Unit tests for the process-level logging guard and the run policy assembled
// by src/composition/. Real configuration, signal and plugin paths stay in
// test/component/cli_test.cpp.

#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>

#include <gtest/gtest.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

#include "application/ports/log_level.h"
#include "application/requests.h"
#include "application/services.h"
#include "application/tasks/main_loop.h"
#include "composition/daemon/run.h"
#include "composition/daemon/startup.h"
#include "composition/shared/gateway_host.hpp"
#include "composition/shared/policy.h"
#include "coro/loop.h"
#include "coro/task.hpp"
#include "infrastructure/http/types.h"
#include "infrastructure/logging/level_scope.h"
#include "infrastructure/logging/spdlog_logger.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "infrastructure/plugin/driver_gateway.h"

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
        const logging::LevelScope scope{app::LogLevel::WARN};
        EXPECT_EQ(spdlog::get_level(), spdlog::level::warn);
    }
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
}

TEST(LogLevelScope, DebugAndTraceEnableDebugFlush) {
    const auto previous_flush = spdlog::default_logger()->flush_level();
    for (const auto& [app_level, spd_level] :
         std::initializer_list<std::pair<app::LogLevel, spdlog::level::level_enum>>{
             {app::LogLevel::DEBUG, spdlog::level::debug}, {app::LogLevel::TRACE, spdlog::level::trace}}) {
        const LogLevelBaseline baseline{spdlog::level::info};
        {
            const logging::LevelScope scope{app_level};
            EXPECT_EQ(spdlog::get_level(), spd_level);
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
        const logging::LevelScope scope{app::LogLevel::ERROR};
        EXPECT_EQ(spdlog::get_level(), spdlog::level::err);
        EXPECT_EQ(spdlog::default_logger()->flush_level(), previous_flush);
    }
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
}

TEST(LogLevelScope, OffSilencesOnlyTheCurrentScope) {
    const LogLevelBaseline baseline{spdlog::level::info};
    {
        const auto scope = logging::LevelScope::silent();
        EXPECT_EQ(spdlog::get_level(), spdlog::level::off);
    }
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
}

TEST(LogLevelScope, NoRequestedLevelLeavesThePipelineAlone) {
    const LogLevelBaseline baseline{spdlog::level::info};
    {
        const logging::LevelScope scope{std::nullopt};
        EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
        spdlog::set_level(spdlog::level::err);
    }
    // Inactive scope does not clobber changes made while it was alive.
    EXPECT_EQ(spdlog::get_level(), spdlog::level::err);
}

TEST(LogLevelScope, TraceRequestMatchesCompileTimeTraceGate) {
    std::ostringstream stream;
    const auto previous_logger = spdlog::default_logger();
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(stream);
    auto test_logger = std::make_shared<spdlog::logger>("level-scope-test", std::move(sink));
    test_logger->set_level(spdlog::level::info);
    spdlog::set_default_logger(std::move(test_logger));

    {
        const logging::LevelScope scope{app::LogLevel::TRACE};
        EXPECT_EQ(spdlog::get_level(), spdlog::level::trace);
    }

    spdlog::set_default_logger(previous_logger);

    const std::string output = stream.str();
    if (!logging::LevelScope::trace_compiled_in()) {
        EXPECT_NE(output.find("YADDNSC_ENABLE_TRACE=ON"), std::string::npos);
    } else {
        EXPECT_EQ(output.find("YADDNSC_ENABLE_TRACE=ON"), std::string::npos);
    }
}

TEST(DaemonProcess, ValidationBudgetMatchesTheRunPathPolicy) {
    EXPECT_EQ(composition::detail::UPDATE_POLICY.driver_validation_budget, std::chrono::milliseconds(5000));
    EXPECT_EQ(composition::detail::UPDATE_POLICY.driver_validation_budget,
              composition::detail::CONFIG_VALIDATION_BUDGET);
}

TEST(DaemonProcess, UpdatePolicyKeepsTheLibraryDefaultsOutsideTheValidationBudget) {
    const app::UpdatePolicy defaults;
    EXPECT_EQ(composition::detail::UPDATE_POLICY.update_budget, defaults.update_budget);
    EXPECT_EQ(composition::detail::UPDATE_POLICY.dns_read_budget, defaults.dns_read_budget);
    EXPECT_EQ(composition::detail::UPDATE_POLICY.ip_source_budget, defaults.ip_source_budget);
    EXPECT_EQ(composition::detail::UPDATE_POLICY.driver_validation_budget,
              composition::detail::CONFIG_VALIDATION_BUDGET);
}

TEST(DaemonProcess, OnlyGracefulShutdownExitsZero) {
    EXPECT_EQ(composition::daemon::detail::run_exit_code(app::MainLoopOutcome::GRACEFUL_SHUTDOWN), EXIT_SUCCESS);
    EXPECT_EQ(composition::daemon::detail::run_exit_code(app::MainLoopOutcome::CONFIGURATION_REJECTED), EXIT_FAILURE);
    EXPECT_EQ(composition::daemon::detail::run_exit_code(app::MainLoopOutcome::UPDATE_TASKS_ENDED), EXIT_FAILURE);
}

TEST(DaemonProcess, EveryNonShutdownOutcomeFailsTheProcess) {
    for (const auto outcome :
         {app::MainLoopOutcome::CONFIGURATION_REJECTED, app::MainLoopOutcome::UPDATE_TASKS_ENDED}) {
        SCOPED_TRACE(static_cast<int>(outcome));
        EXPECT_NE(composition::daemon::detail::run_exit_code(outcome), EXIT_SUCCESS);
    }
}

TEST(DriverGatewayHost, ForwardsReturnValueFromTypedSession) {
    coro::Loop loop;
    const plugin::DriverCatalog catalog;
    const logging::SpdlogLogger logger;
    const http::Options http_options{};

    const auto outcome = composition::detail::run_with_driver_gateway(
        loop, catalog, logger, http_options, [](plugin::DriverGateway& gateway) -> coro::Task<app::MainLoopOutcome> {
            EXPECT_FALSE(gateway.supports_validate("missing"));
            co_return app::MainLoopOutcome::GRACEFUL_SHUTDOWN;
        });

    EXPECT_EQ(outcome, app::MainLoopOutcome::GRACEFUL_SHUTDOWN);
}

TEST(DriverGatewayHost, RunsVoidSessionToCompletion) {
    coro::Loop loop;
    const plugin::DriverCatalog catalog;
    const logging::SpdlogLogger logger;
    const http::Options http_options{};
    bool invoked = false;

    composition::detail::run_with_driver_gateway(loop, catalog, logger, http_options,
                                                 [&](plugin::DriverGateway& gateway) -> coro::Task<void> {
                                                     invoked = !gateway.supports_validate("missing");
                                                     co_return;
                                                 });

    EXPECT_TRUE(invoked);
}

TEST(DriverGatewayHost, PropagatesExceptionFromValueSession) {
    coro::Loop loop;
    const plugin::DriverCatalog catalog;
    const logging::SpdlogLogger logger;
    const http::Options http_options{};

    const auto run_throwing = [&] {
        [[maybe_unused]] const auto value = composition::detail::run_with_driver_gateway(
            loop, catalog, logger, http_options, [](plugin::DriverGateway& gateway) -> coro::Task<int> {
                if (!gateway.supports_validate("missing")) {
                    throw std::runtime_error("gateway session failure");
                }
                co_return 0;
            });
    };
    EXPECT_THROW(run_throwing(), std::runtime_error);
}

TEST(DaemonStartup, MissingConfigReturnsFormattedError) {
    int checkpoints = 0;
    const auto assets = composition::daemon::detail::assemble_startup_assets(
        app::DaemonRequest{"/nonexistent/yaddnsc/config.json"}, [&checkpoints] { ++checkpoints; });

    EXPECT_EQ(checkpoints, 1);
    ASSERT_FALSE(assets.has_value());
    EXPECT_FALSE(assets.error().empty());
}

TEST(DaemonStartup, CheckpointInterruptsBeforeConfigIo) {
    struct Interrupted {};

    EXPECT_THROW([[maybe_unused]] const auto assets = composition::daemon::detail::assemble_startup_assets(
                     app::DaemonRequest{"/nonexistent/yaddnsc/config.json"}, [] { throw Interrupted{}; }),
                 Interrupted);
}
