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

namespace composition::detail {
namespace {

[[nodiscard]] std::vector<domain::ConfigError> wrap_single_error(domain::ConfigError error) {
    return {std::move(error)};
}

}  // namespace

void fill_bootstrap_servers(domain::ResolverSettings& resolver) {
    if (!resolver.bootstrap_servers.empty()) {
        return;
    }
    resolver.bootstrap_servers = dns::parse_resolv_conf();
    if (resolver.bootstrap_servers.empty()) {
        SPDLOG_WARN(
            "No bootstrap DNS servers available (no 'bootstrap_dns' configured and no nameserver found in "
            "'/etc/resolv.conf'); hostname targets will fail to resolve while IP-literal targets are unaffected");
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
