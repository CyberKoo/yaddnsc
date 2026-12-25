//
// config — Glaze-free façade for loading validated runtime/diagnostic config slices.
//

#include "loader.h"

#include <expected>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "infrastructure/config/config.h"
#include "infrastructure/config/normalizer.h"
#include "infrastructure/config/redaction.h"
#include "infrastructure/config/static_validator.h"

namespace Config {

std::expected<domain::RuntimeConfig, std::vector<domain::ConfigError>> validate_and_normalize(const AppConfig& raw) {
    if (auto errors = validate_static(raw); !errors.empty()) {
        return std::unexpected(std::move(errors));
    }
    auto normalized = normalize_with_warnings(raw);
    for (const auto& warning : normalized.warnings) {
        SPDLOG_WARN("{}", warning);
    }
    return std::move(normalized.config);
}

std::expected<domain::RuntimeConfig, std::vector<domain::ConfigError>> load_and_validate_runtime_config(
    const std::string& config_path) {
    return validate_and_normalize(load_config(config_path));
}

std::expected<domain::ResolverSettings, std::vector<domain::ConfigError>> load_and_validate_resolver_settings(
    const std::string& config_path) {
    const auto raw = load_config(config_path);
    if (auto errors = validate_resolver(raw); !errors.empty()) {
        return std::unexpected(std::move(errors));
    }
    return normalize_resolver_settings(raw.resolver, raw.bootstrap_dns);
}

domain::DriverSettings load_driver_settings(const std::string& config_path) {
    const auto raw = load_config(config_path);
    return normalize_driver_settings(raw.drivers);
}

std::string load_redacted_json(const std::string& config_path) {
    return redacted_json(load_config(config_path));
}

RawResolverView load_raw_resolver_view(const std::string& config_path) {
    auto raw = load_config(config_path);
    return RawResolverView{
        .use_custom_servers = raw.resolver.use_custom_servers,
        .servers = std::move(raw.resolver.servers),
        .strategy = raw.resolver.strategy,
    };
}

}  // namespace Config
