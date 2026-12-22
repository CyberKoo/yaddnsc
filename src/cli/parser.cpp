#include "parser.h"

#include <array>
#include <cassert>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>

#include <magic_enum/magic_enum.hpp>

#include "application/ports/log_level.h"
#include "application/requests.h"
#include "cli/command.h"
#include "cli/presenter.h"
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

void register_run(CLI::App& app, std::optional<Cli::Command>& command) {
    auto opts = std::make_shared<app::DaemonRequest>();
    auto* run = app.add_subcommand("run", "Run the DDNS client");
    add_config_option(run, *opts);
    run->callback([&command, opts] { command = *opts; });
}

void register_driver(CLI::App& app, std::optional<Cli::Command>& command) {
    auto* driver = app.add_subcommand("driver", "Manage DDNS driver modules");
    driver->require_subcommand(1);

    auto list_opts = std::make_shared<app::DriverListRequest>();
    auto* list = driver->add_subcommand("list", "List all loaded drivers");
    add_config_option(list, *list_opts);
    list->callback([&command, list_opts] { command = app::DiagnosticRequest{*list_opts}; });

    auto info_opts = std::make_shared<app::DriverInfoRequest>();
    auto* info = driver->add_subcommand("info", "Show detailed information about a driver");
    add_config_option(info, *info_opts);
    info->add_option("name", info_opts->name, "Driver name (e.g. simple, cloudflare)")->required();
    info->callback([&command, info_opts] { command = app::DiagnosticRequest{*info_opts}; });
}

void register_interface(CLI::App& app, std::optional<Cli::Command>& command) {
    auto* iface = app.add_subcommand("interface", "Query network interfaces");
    iface->alias("if");
    iface->alias("net");
    iface->require_subcommand(1);

    auto* list = iface->add_subcommand("list", "List all network interfaces");
    list->callback([&command] { command = app::DiagnosticRequest{app::InterfaceListRequest{}}; });

    auto ip_opts = std::make_shared<app::InterfaceIpRequest>();
    auto* ip = iface->add_subcommand("ip", "Show IP addresses of a network interface");
    ip->add_option("name", ip_opts->name, "Interface name (e.g. eth0, en0)")->required();
    ip->callback([&command, ip_opts] { command = app::DiagnosticRequest{*ip_opts}; });
}

void register_dns(CLI::App& app, std::optional<Cli::Command>& command) {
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

    auto resolve_opts = std::make_shared<DnsResolveOptions>();
    auto* resolve = dns->add_subcommand("resolve", "Resolve a hostname");
    resolve->alias("r");
    add_config_option(resolve, resolve_opts->request);
    resolve->add_option("hostname", resolve_opts->request.host, "Hostname to resolve (e.g. example.com)")->required();
    resolve->add_option("--type", resolve_opts->type_text, record_type_description)
        ->default_str("A")
        ->check(CLI::IsMember(std::vector<std::string>{record_types.begin(), record_types.end()}));
    resolve->callback([&command, resolve_opts] {
        if (const auto type = magic_enum::enum_cast<domain::RecordKind>(resolve_opts->type_text); type.has_value()) {
            resolve_opts->request.type = *type;
        }
        command = app::DiagnosticRequest{resolve_opts->request};
    });

    auto resolver_opts = std::make_shared<app::DnsResolverRequest>();
    auto* resolver = dns->add_subcommand("resolver", "Show configured resolver details");
    add_config_option(resolver, *resolver_opts);
    resolver->callback([&command, resolver_opts] { command = app::DiagnosticRequest{*resolver_opts}; });
}

void register_config(CLI::App& app, std::optional<Cli::Command>& command) {
    auto* cfg = app.add_subcommand("config", "Configuration management");
    cfg->require_subcommand(1);

    auto show_opts = std::make_shared<app::ConfigShowRequest>();
    auto* show = cfg->add_subcommand("show", "Print resolved configuration as JSON");
    show->alias("s");
    add_config_option(show, *show_opts);
    show->callback([&command, show_opts] { command = app::DiagnosticRequest{*show_opts}; });

    auto test_opts = std::make_shared<app::ConfigTestRequest>();
    auto* test = cfg->add_subcommand("test", "Validate configuration file and exit");
    test->alias("t");
    test->add_flag("-q,--quiet", test_opts->quiet, "Suppress success message");
    add_config_option(test, *test_opts);
    test->callback([&command, test_opts] { command = app::DiagnosticRequest{*test_opts}; });
}

void register_info(CLI::App& app, std::optional<Cli::Command>& command) {
    auto* info = app.add_subcommand("info", "Show build configuration");
    info->callback([&command] { command = app::DiagnosticRequest{app::InfoRequest{}}; });
}
}  // anonymous namespace

Cli::ParseResult Cli::parse(int argc, char* argv[]) {
    std::optional<Command> command;
    GlobalOptions options;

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

    register_run(app, command);
    register_driver(app, command);
    register_interface(app, command);
    register_dns(app, command);
    register_config(app, command);
    register_info(app, command);

    try {
        app.parse(argc, argv);
    } catch (const CLI::ParseError& e) {
        return Cli::EarlyExit{.code = app.exit(e)};
    }

    if (!command.has_value()) {
        return Cli::EarlyExit{.code = Cli::present_error(std::runtime_error(
                                  "no subcommand specified. Use --help to see available commands."))};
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
