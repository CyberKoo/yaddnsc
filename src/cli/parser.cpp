#include "parser.h"

#include <array>
#include <cassert>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>

#include <magic_enum/magic_enum.hpp>

#include "application/ports/log_level.h"
#include "application/requests.h"
#include "cli/command.h"
#include "domain/dns/record_kind.h"

#include "version.h"

namespace {

struct GlobalOptions {
    bool debug{false};
    std::string log_level;
};

struct DnsResolveOptions {
    app::DnsResolveRequest request;
    std::string type_text{"A"};
};

/// Stack-allocated backing storage and subcommand handles for CLI11 parsing;
/// inspected synchronously right after app.parse(argc, argv) returns.
struct CliLayout {
    CLI::App* run_cmd{nullptr};
    CLI::App* driver_list_cmd{nullptr};
    CLI::App* driver_info_cmd{nullptr};
    CLI::App* interface_list_cmd{nullptr};
    CLI::App* interface_ip_cmd{nullptr};
    CLI::App* dns_resolve_cmd{nullptr};
    CLI::App* dns_resolver_cmd{nullptr};
    CLI::App* config_show_cmd{nullptr};
    CLI::App* config_test_cmd{nullptr};
    CLI::App* info_cmd{nullptr};

    app::DaemonRequest run;
    app::DriverListRequest driver_list;
    app::DriverInfoRequest driver_info;
    app::InterfaceIpRequest interface_ip;
    DnsResolveOptions dns_resolve;
    app::DnsResolverRequest dns_resolver;
    app::ConfigShowRequest config_show;
    app::ConfigTestRequest config_test;
};

constexpr std::array<std::pair<std::string_view, app::LogLevel>, 5> LOG_LEVEL_OPTIONS{{
    {"error", app::LogLevel::ERROR},
    {"warn", app::LogLevel::WARN},
    {"info", app::LogLevel::INFO},
    {"debug", app::LogLevel::DEBUG},
    {"trace", app::LogLevel::TRACE},
}};

[[nodiscard]] std::optional<app::LogLevel> log_level_from_str(const std::string_view level) noexcept {
    for (const auto& [name, value] : LOG_LEVEL_OPTIONS) {
        if (name == level) {
            return value;
        }
    }
    return std::nullopt;
}

/// Add the shared -c,--config option to a subcommand.
template<typename CommandT>
void add_config_option(CLI::App* subcommand, CommandT& command) {
    subcommand->add_option("-c,--config", command.config_path, "Config file path")
        ->default_str(std::string{app::DEFAULT_CONFIG_PATH})
        ->check(CLI::ExistingFile);
}

void register_run(CLI::App& app, CliLayout& cli) {
    cli.run_cmd = app.add_subcommand("run", "Run the DDNS client");
    add_config_option(cli.run_cmd, cli.run);
}

void register_driver(CLI::App& app, CliLayout& cli) {
    auto* driver = app.add_subcommand("driver", "Manage DDNS driver modules");
    driver->require_subcommand(1);

    cli.driver_list_cmd = driver->add_subcommand("list", "List all loaded drivers");
    add_config_option(cli.driver_list_cmd, cli.driver_list);

    cli.driver_info_cmd = driver->add_subcommand("info", "Show detailed information about a driver");
    add_config_option(cli.driver_info_cmd, cli.driver_info);
    cli.driver_info_cmd->add_option("name", cli.driver_info.name, "Driver name (e.g. simple, cloudflare)")->required();
}

void register_interface(CLI::App& app, CliLayout& cli) {
    auto* iface = app.add_subcommand("interface", "Query network interfaces");
    iface->alias("if");
    iface->alias("net");
    iface->require_subcommand(1);

    cli.interface_list_cmd = iface->add_subcommand("list", "List all network interfaces");

    cli.interface_ip_cmd = iface->add_subcommand("ip", "Show IP addresses of a network interface");
    cli.interface_ip_cmd->add_option("name", cli.interface_ip.name, "Interface name (e.g. eth0, en0)")->required();
}

void register_dns(CLI::App& app, CliLayout& cli) {
    auto* dns = app.add_subcommand("dns", "DNS lookup and diagnostics");
    dns->require_subcommand(1);

    const auto record_types = magic_enum::enum_names<domain::RecordKind>();
    std::string record_type_description{"Record type ("};
    for (std::size_t i = 0; i < record_types.size(); ++i) {
        if (i != 0) {
            record_type_description += ", ";
        }
        record_type_description += record_types[i];
    }
    record_type_description += ')';

    cli.dns_resolve_cmd = dns->add_subcommand("resolve", "Resolve a hostname");
    cli.dns_resolve_cmd->alias("r");
    add_config_option(cli.dns_resolve_cmd, cli.dns_resolve.request);
    cli.dns_resolve_cmd->add_option("hostname", cli.dns_resolve.request.host, "Hostname to resolve (e.g. example.com)")
        ->required();
    cli.dns_resolve_cmd->add_option("--type", cli.dns_resolve.type_text, record_type_description)
        ->default_str("A")
        ->check(CLI::IsMember(std::vector<std::string>{record_types.begin(), record_types.end()}));

    cli.dns_resolver_cmd = dns->add_subcommand("resolver", "Show configured resolver details");
    add_config_option(cli.dns_resolver_cmd, cli.dns_resolver);
}

void register_config(CLI::App& app, CliLayout& cli) {
    auto* cfg = app.add_subcommand("config", "Configuration management");
    cfg->require_subcommand(1);

    cli.config_show_cmd = cfg->add_subcommand("show", "Print resolved configuration as JSON");
    cli.config_show_cmd->alias("s");
    add_config_option(cli.config_show_cmd, cli.config_show);

    cli.config_test_cmd = cfg->add_subcommand("test", "Validate configuration file and exit");
    cli.config_test_cmd->alias("t");
    cli.config_test_cmd->add_flag("-q,--quiet", cli.config_test.quiet, "Suppress success message");
    add_config_option(cli.config_test_cmd, cli.config_test);
}

void register_info(CLI::App& app, CliLayout& cli) {
    cli.info_cmd = app.add_subcommand("info", "Show build configuration");
}

[[nodiscard]] std::optional<Cli::Command> extract_selected_command(CliLayout& cli) {
    if (cli.run_cmd->parsed()) {
        return std::move(cli.run);
    }
    if (cli.driver_list_cmd->parsed()) {
        return app::DiagnosticRequest{std::move(cli.driver_list)};
    }
    if (cli.driver_info_cmd->parsed()) {
        return app::DiagnosticRequest{std::move(cli.driver_info)};
    }
    if (cli.interface_list_cmd->parsed()) {
        return app::DiagnosticRequest{app::InterfaceListRequest{}};
    }
    if (cli.interface_ip_cmd->parsed()) {
        return app::DiagnosticRequest{std::move(cli.interface_ip)};
    }
    if (cli.dns_resolve_cmd->parsed()) {
        if (const auto type = magic_enum::enum_cast<domain::RecordKind>(cli.dns_resolve.type_text); type.has_value()) {
            cli.dns_resolve.request.type = *type;
        }
        return app::DiagnosticRequest{std::move(cli.dns_resolve.request)};
    }
    if (cli.dns_resolver_cmd->parsed()) {
        return app::DiagnosticRequest{std::move(cli.dns_resolver)};
    }
    if (cli.config_show_cmd->parsed()) {
        return app::DiagnosticRequest{std::move(cli.config_show)};
    }
    if (cli.config_test_cmd->parsed()) {
        return app::DiagnosticRequest{std::move(cli.config_test)};
    }
    if (cli.info_cmd->parsed()) {
        return app::DiagnosticRequest{app::InfoRequest{}};
    }
    return std::nullopt;
}

}  // anonymous namespace

Cli::ParseResult Cli::parse(int argc, char* argv[]) {
    GlobalOptions options;
    CliLayout cli;

    CLI::App app{"Yet another DDNS client"};
    app.set_version_flag("-v,--version", std::string(YADDNSC::get_full_version()), "Print version information");
    std::vector<std::string> allowed_log_levels;
    allowed_log_levels.reserve(LOG_LEVEL_OPTIONS.size());
    std::string log_level_description{"Set process-wide log level: "};
    for (std::size_t i = 0; i < LOG_LEVEL_OPTIONS.size(); ++i) {
        if (i != 0) {
            log_level_description += ", ";
        }
        log_level_description += LOG_LEVEL_OPTIONS[i].first;
        allowed_log_levels.emplace_back(LOG_LEVEL_OPTIONS[i].first);
    }
    log_level_description += " (overrides -d)";

    app.add_flag("-d,--debug", options.debug, "Enable verbose (debug) logging");
    app.add_option("--log-level", options.log_level, log_level_description)
        ->check(CLI::IsMember(std::move(allowed_log_levels)));

    register_run(app, cli);
    register_driver(app, cli);
    register_interface(app, cli);
    register_dns(app, cli);
    register_config(app, cli);
    register_info(app, cli);

    try {
        app.parse(argc, argv);
    } catch (const CLI::ParseError& e) {
        return Cli::EarlyExit{.code = app.exit(e)};
    }

    auto command = extract_selected_command(cli);
    if (!command.has_value()) {
        return Cli::ParseError{.message = "no subcommand specified. Use --help to see available commands."};
    }

    std::optional<app::LogLevel> log_level;
    if (!options.log_level.empty()) {
        log_level = log_level_from_str(options.log_level);
        assert(log_level.has_value());
    } else if (options.debug) {
        log_level = app::LogLevel::DEBUG;
    }

    return Cli::Invocation{.command = std::move(*command), .log_level = log_level};
}
