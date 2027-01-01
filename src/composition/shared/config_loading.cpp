#include "config_loading.h"

#include <expected>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "infrastructure/config/loader.h"
#include "infrastructure/dns/bootstrap/resolv_conf.h"
#include "infrastructure/logging/level_enabled.h"
#include "support/fmt.hpp"
#include "support/redact.hpp"

namespace composition::detail {
namespace {

[[nodiscard]] std::vector<domain::ConfigError> wrap_single_error(domain::ConfigError error) {
    return {std::move(error)};
}

[[nodiscard]] std::string format_bootstrap_servers(const std::vector<domain::DnsServer>& servers) {
    std::vector<std::string> formatted;
    formatted.reserve(servers.size());
    for (const auto& server : servers) {
        formatted.push_back(fmt::format("{}:{}", support::redacted_uri_credentials(server.address), server.port));
    }
    return fmt::format("{}", fmt::join(formatted, ", "));
}

}  // namespace

void fill_bootstrap_servers(domain::ResolverSettings& resolver) {
    if (!resolver.bootstrap_servers.empty()) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("Using {} configured bootstrap DNS server(s): {}", resolver.bootstrap_servers.size(),
                         format_bootstrap_servers(resolver.bootstrap_servers));
        }
        return;
    }
    resolver.bootstrap_servers = dns::parse_resolv_conf();
    if (resolver.bootstrap_servers.empty()) {
        SPDLOG_WARN(
            R"(No bootstrap DNS servers available from "bootstrap_dns" or "/etc/resolv.conf"; hostname targets will fail to resolve while IP-literal targets are unaffected)");
    } else if (logging::level_enabled(spdlog::level::debug)) {
        SPDLOG_DEBUG(R"(Using {} bootstrap DNS server(s) from "/etc/resolv.conf": {})",
                     resolver.bootstrap_servers.size(), format_bootstrap_servers(resolver.bootstrap_servers));
    }
}

std::expected<domain::RuntimeConfig, std::vector<domain::ConfigError>> load_runtime_config(
    const std::string& config_path) {
    return config::load_file(config_path)
        .transform_error(wrap_single_error)
        .and_then(config::validate_runtime)
        .transform([](const config::ValidatedRuntimeDocument& validated) {
            auto normalized = config::normalize_runtime(validated);
            for (const auto& warning : normalized.warnings) {
                SPDLOG_WARN("{}", warning);
            }
            fill_bootstrap_servers(normalized.config.resolver);
            return std::move(normalized.config);
        });
}

std::expected<domain::ResolverSettings, std::vector<domain::ConfigError>> load_resolver_config(
    const std::string& config_path) {
    return config::load_file(config_path)
        .transform_error(wrap_single_error)
        .and_then(config::validate_resolver)
        .transform([](const config::ValidatedResolverDocument& validated) {
            auto resolver = config::normalize_resolver(validated);
            fill_bootstrap_servers(resolver);
            return resolver;
        });
}

}  // namespace composition::detail
