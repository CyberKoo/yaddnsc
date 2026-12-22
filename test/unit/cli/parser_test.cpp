//
// Unit tests for the CLI parser (src/cli/parser.*): routing, aliases, options.
// Pure parsing — no I/O beyond temp config files, no dispatch.
// =============================================================================

#include "cli/parser.h"

#include <array>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <magic_enum/magic_enum.hpp>
#include <unistd.h>

#include "application/ports/log_level.h"
#include "application/requests.h"
#include "cli/command.h"
#include "fixtures/cli_test_support.h"
#include "fixtures/sample_config.h"

using namespace CliTestSupport;

namespace {

template<typename Request>
[[nodiscard]] const Request& get_diagnostic(const Cli::Command& command) {
    return std::get<Request>(std::get<app::DiagnosticRequest>(command));
}

template<typename Request>
[[nodiscard]] bool holds_diagnostic(const Cli::Command& command) {
    const auto* diagnostic = std::get_if<app::DiagnosticRequest>(&command);
    return diagnostic != nullptr && std::holds_alternative<Request>(*diagnostic);
}

[[nodiscard]] const Cli::Invocation* as_invocation(const Cli::ParseResult& result) {
    return std::get_if<Cli::Invocation>(&result);
}

[[nodiscard]] const Cli::EarlyExit* as_exit(const Cli::ParseResult& result) {
    return std::get_if<Cli::EarlyExit>(&result);
}

}  // namespace

TEST(CliParseTest, NoArgs_ReturnsFailureWithoutCommand) {
    const auto result = parse({"yaddnsc"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_NE(exit->code, 0);
}

// The no-subcommand fallback has no presenter entry of its own: it hands the
// reason to Cli::present_error, so the wording and the exit code stay the one
// the presenter's "Error: " contract owns.
TEST(CliParseTest, NoArgs_PrintsThePresentersErrorLine) {
    StreamCapture err{STDERR_FILENO};
    const auto result = parse({"yaddnsc"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_EQ(exit->code, EXIT_FAILURE);
    EXPECT_EQ(err.str(), "Error: no subcommand specified. Use --help to see available commands.\n");
}

TEST(CliParseTest, VersionFlag_ExitsZero) {
    const auto result = parse({"yaddnsc", "--version"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_EQ(exit->code, 0);
}

TEST(CliParseTest, ShortVersionFlag_ExitsZero) {
    const auto result = parse({"yaddnsc", "-v"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_EQ(exit->code, 0);
}

TEST(CliParseTest, HelpFlag_ExitsZero) {
    const auto result = parse({"yaddnsc", "--help"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_EQ(exit->code, 0);
}

TEST(CliParseTest, UnknownSubcommand_Fails) {
    const auto result = parse({"yaddnsc", "frobnicate"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_NE(exit->code, 0);
}

TEST(CliParseTest, Run_DefaultConfig) {
    const auto result = parse({"yaddnsc", "run"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    const auto& cmd = std::get<app::DaemonRequest>(invocation->command);
    EXPECT_EQ(cmd.config_path, "config.json");
    EXPECT_FALSE(invocation->log_level.has_value());
}

TEST(CliParseTest, GlobalDebugFlag_SetsProcessLogLevel) {
    const auto result = parse({"yaddnsc", "-d", "run"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    EXPECT_EQ(invocation->log_level, app::LogLevel::DEBUG);
}

TEST(CliParseTest, GlobalLongDebugFlag_SetsProcessLogLevel) {
    const auto result = parse({"yaddnsc", "--debug", "run"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    EXPECT_EQ(invocation->log_level, app::LogLevel::DEBUG);
}

TEST(CliParseTest, GlobalLogLevelVocabulary_IsNormalizedAtTheBoundary) {
    const std::array<std::pair<std::string_view, app::LogLevel>, 5> cases{{
        {"error", app::LogLevel::ERROR},
        {"warn", app::LogLevel::WARN},
        {"info", app::LogLevel::INFO},
        {"debug", app::LogLevel::DEBUG},
        {"trace", app::LogLevel::TRACE},
    }};

    for (const auto& [token, expected] : cases) {
        SCOPED_TRACE(token);
        const auto result = parse({"yaddnsc", "--log-level", std::string(token), "run"});
        const auto* invocation = as_invocation(result);
        ASSERT_NE(invocation, nullptr);
        ASSERT_TRUE(invocation->log_level.has_value());
        EXPECT_EQ(*invocation->log_level, expected);
    }
}

TEST(CliParseTest, GlobalLogLevelRejectsCriticalAndMixedCase) {
    for (const auto token : {"critical", "CRITICAL", "DEBUG", "Debug", "Trace"}) {
        SCOPED_TRACE(token);
        const auto result = parse({"yaddnsc", "--log-level", token, "run"});

        const auto* exit = as_exit(result);
        ASSERT_NE(exit, nullptr);
        EXPECT_NE(exit->code, 0);
    }
}

TEST(CliParseTest, GlobalLogLevelOverridesDebug) {
    const std::array<std::vector<std::string>, 2> cases{{
        {"yaddnsc", "-d", "--log-level", "warn", "run"},
        {"yaddnsc", "--log-level", "warn", "-d", "run"},
    }};

    for (const auto& args : cases) {
        const auto result = parse(args);
        const auto* invocation = as_invocation(result);
        ASSERT_NE(invocation, nullptr);
        ASSERT_TRUE(invocation->log_level.has_value());
        EXPECT_EQ(*invocation->log_level, app::LogLevel::WARN);
    }
}

TEST(CliParseTest, GlobalDebugFlag_AppliesToDiagnosticCommand) {
    for (const auto flag : {"-d", "--debug"}) {
        SCOPED_TRACE(flag);
        const auto result = parse({"yaddnsc", flag, "dns", "resolve", "example.com"});

        const auto* invocation = as_invocation(result);
        ASSERT_NE(invocation, nullptr);
        ASSERT_TRUE(holds_diagnostic<app::DnsResolveRequest>(invocation->command));
        EXPECT_EQ(invocation->log_level, app::LogLevel::DEBUG);
    }
}

TEST(CliParseTest, GlobalLogLevel_AppliesToDiagnosticCommand) {
    const auto result = parse({"yaddnsc", "--log-level=trace", "dns", "resolve", "example.com"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    ASSERT_TRUE(holds_diagnostic<app::DnsResolveRequest>(invocation->command));
    EXPECT_EQ(invocation->log_level, app::LogLevel::TRACE);
}

TEST(CliParseTest, GlobalLoggingOptions_AfterSubcommand_Fail) {
    const std::array<std::vector<std::string>, 3> cases{{
        {"yaddnsc", "run", "-d"},
        {"yaddnsc", "run", "--log-level=debug"},
        {"yaddnsc", "dns", "resolve", "example.com", "--log-level=trace"},
    }};

    for (const auto& args : cases) {
        const auto result = parse(args);
        const auto* exit = as_exit(result);
        ASSERT_NE(exit, nullptr);
        EXPECT_NE(exit->code, 0);
    }
}

TEST(CliParseTest, Run_WithConfigPath) {
    TempConfigFile cfg{std::string(Fixtures::MINIMAL_CONFIG)};
    const auto result = parse({"yaddnsc", "run", "-c", cfg.path()});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    EXPECT_EQ(std::get<app::DaemonRequest>(invocation->command).config_path, cfg.path());
}

TEST(CliParseTest, Run_NonExistentConfig_Fails) {
    const auto result = parse({"yaddnsc", "run", "-c", "/nonexistent/yaddnsc_config.json"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_NE(exit->code, 0);
}

TEST(CliParseTest, Dns_WithoutSubcommand_Fails) {
    const auto result = parse({"yaddnsc", "dns"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_NE(exit->code, 0);
}

TEST(CliParseTest, Driver_WithoutSubcommand_Fails) {
    const auto result = parse({"yaddnsc", "driver"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_NE(exit->code, 0);
}

TEST(CliParseTest, DriverList_Parses) {
    TempConfigFile cfg{std::string(Fixtures::MINIMAL_CONFIG)};
    const auto result = parse({"yaddnsc", "driver", "list", "-c", cfg.path()});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    EXPECT_EQ(get_diagnostic<app::DriverListRequest>(invocation->command).config_path, cfg.path());
}

TEST(CliParseTest, DriverInfo_ParsesName) {
    const auto result = parse({"yaddnsc", "driver", "info", "cloudflare"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    const auto& cmd = get_diagnostic<app::DriverInfoRequest>(invocation->command);
    EXPECT_EQ(cmd.name, "cloudflare");
    EXPECT_EQ(cmd.config_path, "config.json");
}

TEST(CliParseTest, DriverInfo_RequiresName) {
    const auto result = parse({"yaddnsc", "driver", "info"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_NE(exit->code, 0);
}

TEST(CliParseTest, InterfaceAliases_ParseToSameCommand) {
    for (const auto& alias : {"interface", "if", "net"}) {
        const auto result = parse({"yaddnsc", alias, "list"});
        const auto* invocation = as_invocation(result);
        ASSERT_NE(invocation, nullptr) << "alias: " << alias;
        EXPECT_TRUE(holds_diagnostic<app::InterfaceListRequest>(invocation->command)) << "alias: " << alias;
    }
}

TEST(CliParseTest, InterfaceIp_ParsesName) {
    const auto result = parse({"yaddnsc", "interface", "ip", "eth0"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    EXPECT_EQ(get_diagnostic<app::InterfaceIpRequest>(invocation->command).name, "eth0");
}

TEST(CliParseTest, DnsResolve_ParsesHostAndDefaultType) {
    const auto result = parse({"yaddnsc", "dns", "resolve", "example.com"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    const auto& cmd = get_diagnostic<app::DnsResolveRequest>(invocation->command);
    EXPECT_EQ(cmd.host, "example.com");
    EXPECT_EQ(cmd.type, domain::RecordKind::A);
}

TEST(CliParseTest, DnsResolve_AliasAndType) {
    const auto result = parse({"yaddnsc", "dns", "r", "example.com", "--type", "AAAA"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    const auto& cmd = get_diagnostic<app::DnsResolveRequest>(invocation->command);
    EXPECT_EQ(cmd.host, "example.com");
    EXPECT_EQ(cmd.type, domain::RecordKind::AAAA);
}

TEST(CliParseTest, DnsResolve_EveryReflectedType_Parses) {
    for (const auto type_name : magic_enum::enum_names<domain::RecordKind>()) {
        SCOPED_TRACE(type_name);
        const auto result = parse({"yaddnsc", "dns", "resolve", "example.com", "--type", std::string(type_name)});

        const auto* invocation = as_invocation(result);
        ASSERT_NE(invocation, nullptr);
        const auto& cmd = get_diagnostic<app::DnsResolveRequest>(invocation->command);
        const auto expected = magic_enum::enum_cast<domain::RecordKind>(type_name);
        ASSERT_TRUE(expected.has_value());
        EXPECT_EQ(cmd.type, *expected);
    }
}

TEST(CliParseTest, DnsResolve_InvalidType_Fails) {
    const auto result = parse({"yaddnsc", "dns", "resolve", "example.com", "--type", "BOGUS"});

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_NE(exit->code, 0);
}

TEST(CliParseTest, DnsResolver_Parses) {
    const auto result = parse({"yaddnsc", "dns", "resolver"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    EXPECT_TRUE(holds_diagnostic<app::DnsResolverRequest>(invocation->command));
}

TEST(CliParseTest, ConfigShow_AliasParses) {
    for (const auto& alias : {"show", "s"}) {
        const auto result = parse({"yaddnsc", "config", alias});
        const auto* invocation = as_invocation(result);
        ASSERT_NE(invocation, nullptr) << "alias: " << alias;
        EXPECT_TRUE(holds_diagnostic<app::ConfigShowRequest>(invocation->command)) << "alias: " << alias;
    }
}

TEST(CliParseTest, ConfigTest_AliasAndQuietFlag) {
    const auto result = parse({"yaddnsc", "config", "t", "-q"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    const auto& cmd = get_diagnostic<app::ConfigTestRequest>(invocation->command);
    EXPECT_TRUE(cmd.quiet);
    EXPECT_EQ(cmd.config_path, "config.json");
}

TEST(CliParseTest, ConfigTest_LongQuietFlag) {
    const auto result = parse({"yaddnsc", "config", "test", "--quiet"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    EXPECT_TRUE(get_diagnostic<app::ConfigTestRequest>(invocation->command).quiet);
}

TEST(CliParseTest, Info_Parses) {
    const auto result = parse({"yaddnsc", "info"});

    const auto* invocation = as_invocation(result);
    ASSERT_NE(invocation, nullptr);
    EXPECT_TRUE(holds_diagnostic<app::InfoRequest>(invocation->command));
}

// Locked CLI behaviour: -v/--version prints "yaddnsc/<version>" and exits zero.
TEST(CliParseTest, VersionFlag_PrintsProgramAndVersion) {
    StdoutCapture capture;
    const auto result = parse({"yaddnsc", "--version"});
    const std::string out = capture.str();

    const auto* exit = as_exit(result);
    ASSERT_NE(exit, nullptr);
    EXPECT_EQ(exit->code, EXIT_SUCCESS);
    EXPECT_NE(out.find("yaddnsc/"), std::string::npos);
}
