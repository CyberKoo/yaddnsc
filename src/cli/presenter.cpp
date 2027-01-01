#include "presenter.h"

#include <cstdlib>
#include <expected>
#include <iostream>
#include <optional>
#include <print>
#include <ranges>
#include <span>
#include <string_view>

#include <magic_enum/magic_enum.hpp>
#include <yaddnsc/util/format.hpp>

#include "application/diagnostics.h"
#include "application/ports/driver_catalog.h"
#include "application/ports/network_interfaces.h"
#include "domain/config/dns_config.h"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error_info.h"
#include "domain/error/error.h"
#include "domain/network/address_family.h"
#include "domain/network/inet_address.h"
#include "support/fmt.hpp"

#include "build_id.hpp"
#include "min_update_interval.h"
#include "resolver_config.h"
#include "version.h"

namespace {
std::string driver_description_error(std::string_view name, const domain::DriverError& error) {
    if (error.code == domain::DriverError::Code::NOT_FOUND) {
        return fmt::format("Driver '{}' is not loaded", name);
    }
    return error.message;
}
}  // namespace

int cli::present_driver_list(const std::span<const app::DriverListItem> items) {
    if (items.empty()) {
        std::println("No drivers loaded.");
        return EXIT_SUCCESS;
    }

    std::println("Loaded drivers ({}):", items.size());
    for (const auto& item : items) {
        if (item.detail.has_value()) {
            const auto& detail = *item.detail;
            std::println("  {} — {} (v{}, by {})", detail.name, detail.description, detail.version, detail.author);
        } else {
            std::println("  {} — (failed to query details: {})", item.name,
                         driver_description_error(item.name, item.detail.error()));
        }
    }
    return EXIT_SUCCESS;
}

int cli::present_driver_info(std::string_view name,
                             const std::expected<app::DriverDescription, domain::DriverError>& result) {
    if (!result) {
        std::println(std::cerr, "Error: {}", driver_description_error(name, result.error()));
        return EXIT_FAILURE;
    }
    const auto& detail = *result;
    std::println(
        "Name:        {}\n"
        "Description: {}\n"
        "Author:      {}\n"
        "Version:     {}",
        detail.name, detail.description, detail.author, detail.version);
    return EXIT_SUCCESS;
}

int cli::present_interface_list(const std::span<const app::InterfaceInfo> items) {
    if (items.empty()) {
        std::println("No network interfaces found.");
        return EXIT_SUCCESS;
    }

    std::println("Network interfaces ({}):", items.size());
    for (const auto& item : items) {
        std::print("  {}", item.name);
        if (!item.addresses.empty()) {
            const auto address_strings = item.addresses | std::views::transform([](const domain::InetAddress& addr) {
                                             return addr.to_string();
                                         });
            std::print(" ({})", fmt::format("{}", fmt::join(address_strings, ", ")));
        }
        std::println("");
    }
    return EXIT_SUCCESS;
}

int cli::present_interface_ip(const std::string_view name,
                              const std::optional<std::vector<domain::InetAddress>>& addresses) {
    if (!addresses.has_value()) {
        std::println(std::cerr, "Error: Interface {} not found", name);
        return EXIT_FAILURE;
    }
    std::println("Interface: {}", name);
    for (const auto& addr : *addresses) {
        std::println("  {} ({})", addr.to_string(), addr.get_family() == domain::AddressFamily::IPV4 ? "IPv4" : "IPv6");
    }
    return EXIT_SUCCESS;
}

int cli::present_dns_resolve(const app::DnsResolveOutcome& outcome) {
    const auto type = domain::record_kind_to_str(outcome.type);
    if (!outcome.lookup.has_value()) {
        std::println("DNS lookup for {} ({}) failed: {}", outcome.host, type, outcome.lookup.error().message);
        return EXIT_SUCCESS;
    }

    if (outcome.lookup->empty()) {
        std::println("DNS lookup for {} ({}) returned no records", outcome.host, type);
        return EXIT_SUCCESS;
    }

    std::println(
        "DNS lookup result:\n"
        "  Host:  {}\n"
        "  Type:  {}\n"
        "  Value: {}",
        outcome.host, type, fmt::format("{}", fmt::join(*outcome.lookup, ", ")));
    return EXIT_SUCCESS;
}

namespace {
[[nodiscard]] std::string format_resolver_server(const cli::DnsServerView& server) {
    if (!server.endpoint.has_value()) {
        // Display helper must never fail: show the raw address as-is.
        return server.original;
    }
    const auto& endpoint = *server.endpoint;
    if (endpoint.has_scheme) {
        std::string display = endpoint.origin;
        if (!endpoint.path.empty() && endpoint.path != "/") {
            display += endpoint.path;
        }
        return display;
    }
    return fmt::format("{}:{}", endpoint.host_literal, server.port);
}

}  // namespace

int cli::present_dns_resolver(const bool use_custom_servers, const domain::ResolverStrategy strategy,
                              const std::span<const DnsServerView> servers) {
    std::println(
        "DNS resolver configuration:\n"
        "  Custom server: {}\n"
        "  Strategy:      {}",
        use_custom_servers ? "yes" : "no", magic_enum::enum_name(strategy));

    if (!servers.empty()) {
        std::println("  Servers ({}):", servers.size());
        for (const auto& server : servers) {
            std::println("    - {}", format_resolver_server(server));
        }
    }

    return EXIT_SUCCESS;
}

int cli::present_config_show(const std::string_view json) {
    std::println("{}", json);
    return EXIT_SUCCESS;
}

int cli::present_config_test(const ConfigTestOutcome& outcome) {
    if (!outcome.error.has_value()) {
        if (!outcome.quiet) {
            std::println("Configuration file test passed");
        }
        return EXIT_SUCCESS;
    }

    const auto& error = *outcome.error;
    switch (error.kind) {
        case ConfigTestError::Kind::VERIFICATION:
            for (const auto& message : error.messages) {
                std::println(std::cerr, "Configuration verification failed: {}", message);
            }
            break;
        case ConfigTestError::Kind::FATAL:
            for (const auto& message : error.messages) {
                std::println(std::cerr, "Fatal error: unrecoverable exception: {}", message);
            }
            break;
        case ConfigTestError::Kind::GENERIC:
            for (const auto& message : error.messages) {
                std::println(std::cerr, "Failed to validate configuration: {}", message);
            }
            break;
    }
    return EXIT_FAILURE;
}

int cli::present_info(const std::optional<std::string_view> http2_version) {
    std::println("Build configuration:");
    std::println("  {:<20} {}", "Version:", yaddnsc::get_full_version());
    std::println("  {:<20} {}", "Build ID:", BuildId::full_id());
    std::println("  {:<20} {}", "C library:", BuildId::LIBC_TYPE);
    if (BuildId::GLIBCXX_CXX11_ABI) {
        std::println("  {:<20} {} (_GLIBCXX_USE_CXX11_ABI=1)", "Compiler ABI:", BuildId::COMPILER_ABI);
    } else {
        std::println("  {:<20} {}", "Compiler ABI:", BuildId::COMPILER_ABI);
    }
    std::println("  {:<20} 0x{:016X}", "Compiler ID hash:", BuildId::COMPILER_ID_HASH);

    std::println("  {:<20} C++{}", "C++ standard:", __cplusplus / 100 % 100);

    std::println("  {:<20} {}", "DNS resolver:", "Native (built-in)");

    std::println("  {:<20} {}:{}", "Default DNS:", YADDNSC_DEFAULT_DNS_SERVER, YADDNSC_DEFAULT_DNS_PORT);

    std::println("  {:<20} {}s", "Min update interval:", YADDNSC_MIN_UPDATE_INTERVAL);

    if (http2_version.has_value()) {
        std::println("  {:<20} enabled (libnghttp2 {})", "HTTP/2:", *http2_version);
    } else {
        std::println("  {:<20} disabled (libnghttp2 not found)", "HTTP/2:");
    }

#ifdef YADDNSC_USE_STD_FORMAT
    std::println("  {:<20} {}", "Format library:", "std::format");
#else
    std::println("  {:<20} {}", "Format library:", "fmt");
#endif

#ifdef YADDNSC_USE_SYSTEM_SPDLOG
    std::println("  {:<20} {}", "spdlog:", "system package");
#else
    std::println("  {:<20} {}", "spdlog:", "bundled");
#endif

    return EXIT_SUCCESS;
}

int cli::present_error(const std::string_view message) {
    std::println(std::cerr, "Error: {}", message);
    return EXIT_FAILURE;
}

int cli::present_error(const std::exception& e) {
    return present_error(e.what());
}
