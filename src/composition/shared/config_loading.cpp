#include "config_loading.h"

#include <expected>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "infrastructure/config/loader.h"
#include "infrastructure/dns/bootstrap/resolv_conf.h"

namespace composition::detail {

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
    auto config = config::load_and_validate_runtime_config(config_path);
    if (!config.has_value()) {
        return config;
    }
    fill_bootstrap_servers(config->resolver);
    return config;
}

std::expected<domain::ResolverSettings, std::vector<domain::ConfigError>> load_resolver_config(
    const std::string& config_path) {
    auto resolver = config::load_and_validate_resolver_settings(config_path);
    if (!resolver.has_value()) {
        return resolver;
    }
    fill_bootstrap_servers(*resolver);
    return resolver;
}

std::vector<std::string> collect_config_error_messages(std::span<const domain::ConfigError> errors) {
    std::vector<std::string> messages;
    messages.reserve(errors.size());
    for (const auto& error : errors) {
        messages.push_back(error.message);
    }
    return messages;
}

std::string format_config_errors(std::span<const domain::ConfigError> errors) {
    if (errors.empty()) {
        return {};
    }
    std::size_t total = errors.size() - 1;
    for (const auto& error : errors) {
        total += error.message.size();
    }
    std::string joined;
    joined.reserve(total);
    for (const auto& error : errors) {
        if (!joined.empty()) {
            joined += '\n';
        }
        joined += error.message;
    }
    return joined;
}

}  // namespace composition::detail
