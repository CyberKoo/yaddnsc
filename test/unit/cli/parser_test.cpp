//
// Unit tests for the CLI parser (src/cli/parser.*): routing, aliases, options.
// Pure parsing — no I/O beyond temp config files, no dispatch.
// =============================================================================

#include "cli/parser.h"

#include <array>
#include <cstdlib>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <magic_enum/magic_enum.hpp>
#include <unistd.h>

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

}  // namespace

TEST(CliParseTest, NoArgs_ReturnsFailureWithoutCommand) {
    const auto result = parse({"yaddnsc"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_NE(result.exit_code, 0);
}

// The no-subcommand fallback has no presenter entry of its own: it hands the
// reason to Cli::present_error, so the wording and the exit code stay the one
// the presenter's "Error: " contract owns.
TEST(CliParseTest, NoArgs_PrintsThePresentersErrorLine) {
    StreamCapture err{STDERR_FILENO};
    const auto result = parse({"yaddnsc"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_EQ(result.exit_code, EXIT_FAILURE);
    EXPECT_EQ(err.str(), "Error: no subcommand specified. Use --help to see available commands.\n");
}

TEST(CliParseTest, VersionFlag_ExitsZero) {
    const auto result = parse({"yaddnsc", "--version"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_EQ(result.exit_code, 0);
}

TEST(CliParseTest, ShortVersionFlag_ExitsZero) {
    const auto result = parse({"yaddnsc", "-v"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_EQ(result.exit_code, 0);
}

TEST(CliParseTest, HelpFlag_ExitsZero) {
    const auto result = parse({"yaddnsc", "--help"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_EQ(result.exit_code, 0);
}

TEST(CliParseTest, UnknownSubcommand_Fails) {
    const auto result = parse({"yaddnsc", "frobnicate"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_NE(result.exit_code, 0);
}

TEST(CliParseTest, Run_DefaultConfig) {
    const auto result = parse({"yaddnsc", "run"});

    ASSERT_TRUE(result.command.has_value());
    const auto& cmd = std::get<app::DaemonRequest>(*result.command);
    EXPECT_EQ(cmd.config_path, "config.json");
    EXPECT_FALSE(cmd.log_level.has_value());
}

TEST(CliParseTest, Run_DebugFlag) {
    const auto result = parse({"yaddnsc", "run", "-d"});

    ASSERT_TRUE(result.command.has_value());
    EXPECT_EQ(std::get<app::DaemonRequest>(*result.command).log_level, app::LogLevel::DEBUG);
}

TEST(CliParseTest, Run_LongDebugFlag) {
    const auto result = parse({"yaddnsc", "run", "--debug"});

    ASSERT_TRUE(result.command.has_value());
    EXPECT_EQ(std::get<app::DaemonRequest>(*result.command).log_level, app::LogLevel::DEBUG);
}

TEST(CliParseTest, Run_LogLevelVocabulary_IsNormalizedAtTheBoundary) {
    const std::array<std::pair<std::string_view, app::LogLevel>, 5> cases{{
        {"error", app::LogLevel::ERROR},
        {"warn", app::LogLevel::WARN},
        {"info", app::LogLevel::INFO},
        {"debug", app::LogLevel::DEBUG},
        {"trace", app::LogLevel::TRACE},
    }};

    for (const auto& [token, expected] : cases) {
        SCOPED_TRACE(token);
        const auto result = parse({"yaddnsc", "run", "--log-level", std::string(token)});
        ASSERT_TRUE(result.command.has_value());
        const auto& request = std::get<app::DaemonRequest>(*result.command);
        ASSERT_TRUE(request.log_level.has_value());
        EXPECT_EQ(*request.log_level, expected);
    }
}

TEST(CliParseTest, Run_LogLevelRejectsCriticalAndMixedCase) {
    for (const auto token : {"critical", "CRITICAL", "DEBUG", "Debug", "Trace"}) {
        SCOPED_TRACE(token);
        const auto result = parse({"yaddnsc", "run", "--log-level", token});

        EXPECT_FALSE(result.command.has_value());
        EXPECT_NE(result.exit_code, 0);
    }
}

TEST(CliParseTest, Run_LogLevelOverridesDebug) {
    const auto result = parse({"yaddnsc", "run", "-d", "--log-level", "warn"});

    ASSERT_TRUE(result.command.has_value());
    const auto& request = std::get<app::DaemonRequest>(*result.command);
    ASSERT_TRUE(request.log_level.has_value());
    EXPECT_EQ(*request.log_level, app::LogLevel::WARN);
}

TEST(CliParseTest, Run_WithConfigPath) {
    TempConfigFile cfg{std::string(Fixtures::MINIMAL_CONFIG)};
    const auto result = parse({"yaddnsc", "run", "-c", cfg.path()});

    ASSERT_TRUE(result.command.has_value());
    EXPECT_EQ(std::get<app::DaemonRequest>(*result.command).config_path, cfg.path());
}

TEST(CliParseTest, Run_NonExistentConfig_Fails) {
    const auto result = parse({"yaddnsc", "run", "-c", "/nonexistent/yaddnsc_config.json"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_NE(result.exit_code, 0);
}

TEST(CliParseTest, Dns_WithoutSubcommand_Fails) {
    const auto result = parse({"yaddnsc", "dns"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_NE(result.exit_code, 0);
}

TEST(CliParseTest, Driver_WithoutSubcommand_Fails) {
    const auto result = parse({"yaddnsc", "driver"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_NE(result.exit_code, 0);
}

TEST(CliParseTest, DriverList_Parses) {
    TempConfigFile cfg{std::string(Fixtures::MINIMAL_CONFIG)};
    const auto result = parse({"yaddnsc", "driver", "list", "-c", cfg.path()});

    ASSERT_TRUE(result.command.has_value());
    EXPECT_EQ(get_diagnostic<app::DriverListRequest>(*result.command).config_path, cfg.path());
}

TEST(CliParseTest, DriverInfo_ParsesName) {
    const auto result = parse({"yaddnsc", "driver", "info", "cloudflare"});

    ASSERT_TRUE(result.command.has_value());
    const auto& cmd = get_diagnostic<app::DriverInfoRequest>(*result.command);
    EXPECT_EQ(cmd.name, "cloudflare");
    EXPECT_EQ(cmd.config_path, "config.json");
}

TEST(CliParseTest, DriverInfo_RequiresName) {
    const auto result = parse({"yaddnsc", "driver", "info"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_NE(result.exit_code, 0);
}

TEST(CliParseTest, InterfaceAliases_ParseToSameCommand) {
    for (const auto& alias : {"interface", "if", "net"}) {
        const auto result = parse({"yaddnsc", alias, "list"});
        ASSERT_TRUE(result.command.has_value()) << "alias: " << alias;
        EXPECT_TRUE(holds_diagnostic<app::InterfaceListRequest>(*result.command)) << "alias: " << alias;
    }
}

TEST(CliParseTest, InterfaceIp_ParsesName) {
    const auto result = parse({"yaddnsc", "interface", "ip", "eth0"});

    ASSERT_TRUE(result.command.has_value());
    EXPECT_EQ(get_diagnostic<app::InterfaceIpRequest>(*result.command).name, "eth0");
}

TEST(CliParseTest, DnsResolve_ParsesHostAndDefaultType) {
    const auto result = parse({"yaddnsc", "dns", "resolve", "example.com"});

    ASSERT_TRUE(result.command.has_value());
    const auto& cmd = get_diagnostic<app::DnsResolveRequest>(*result.command);
    EXPECT_EQ(cmd.host, "example.com");
    EXPECT_EQ(cmd.type, domain::RecordKind::A);
}

TEST(CliParseTest, DnsResolve_AliasAndType) {
    const auto result = parse({"yaddnsc", "dns", "r", "example.com", "--type", "AAAA"});

    ASSERT_TRUE(result.command.has_value());
    const auto& cmd = get_diagnostic<app::DnsResolveRequest>(*result.command);
    EXPECT_EQ(cmd.host, "example.com");
    EXPECT_EQ(cmd.type, domain::RecordKind::AAAA);
}

TEST(CliParseTest, DnsResolve_EveryReflectedType_Parses) {
    for (const auto type_name : magic_enum::enum_names<domain::RecordKind>()) {
        SCOPED_TRACE(type_name);
        const auto result = parse({"yaddnsc", "dns", "resolve", "example.com", "--type", std::string(type_name)});

        ASSERT_TRUE(result.command.has_value());
        const auto& cmd = get_diagnostic<app::DnsResolveRequest>(*result.command);
        const auto expected = magic_enum::enum_cast<domain::RecordKind>(type_name);
        ASSERT_TRUE(expected.has_value());
        EXPECT_EQ(cmd.type, *expected);
    }
}

TEST(CliParseTest, DnsResolve_InvalidType_Fails) {
    const auto result = parse({"yaddnsc", "dns", "resolve", "example.com", "--type", "BOGUS"});

    EXPECT_FALSE(result.command.has_value());
    EXPECT_NE(result.exit_code, 0);
}

TEST(CliParseTest, DnsResolver_Parses) {
    const auto result = parse({"yaddnsc", "dns", "resolver"});

    ASSERT_TRUE(result.command.has_value());
    EXPECT_TRUE(holds_diagnostic<app::DnsResolverRequest>(*result.command));
}

TEST(CliParseTest, ConfigShow_AliasParses) {
    for (const auto& alias : {"show", "s"}) {
        const auto result = parse({"yaddnsc", "config", alias});
        ASSERT_TRUE(result.command.has_value()) << "alias: " << alias;
        EXPECT_TRUE(holds_diagnostic<app::ConfigShowRequest>(*result.command)) << "alias: " << alias;
    }
}

TEST(CliParseTest, ConfigTest_AliasAndQuietFlag) {
    const auto result = parse({"yaddnsc", "config", "t", "-q"});

    ASSERT_TRUE(result.command.has_value());
    const auto& cmd = get_diagnostic<app::ConfigTestRequest>(*result.command);
    EXPECT_TRUE(cmd.quiet);
    EXPECT_EQ(cmd.config_path, "config.json");
}

TEST(CliParseTest, ConfigTest_LongQuietFlag) {
    const auto result = parse({"yaddnsc", "config", "test", "--quiet"});

    ASSERT_TRUE(result.command.has_value());
    EXPECT_TRUE(get_diagnostic<app::ConfigTestRequest>(*result.command).quiet);
}

TEST(CliParseTest, Info_Parses) {
    const auto result = parse({"yaddnsc", "info"});

    ASSERT_TRUE(result.command.has_value());
    EXPECT_TRUE(holds_diagnostic<app::InfoRequest>(*result.command));
}

// Locked CLI behaviour: -v/--version prints "yaddnsc/<version>" and exits zero.
TEST(CliParseTest, VersionFlag_PrintsProgramAndVersion) {
    StdoutCapture capture;
    const auto result = parse({"yaddnsc", "--version"});
    const std::string out = capture.str();

    EXPECT_EQ(result.exit_code, EXIT_SUCCESS);
    EXPECT_NE(out.find("yaddnsc/"), std::string::npos);
}
