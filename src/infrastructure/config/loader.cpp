//
// config — Glaze-free façade for loading validated runtime/diagnostic config slices.
//

#include "loader.h"

#include <expected>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "infrastructure/config/detail/config.h"
#include "infrastructure/config/detail/normalizer.h"
#include "infrastructure/config/detail/redaction.h"
#include "infrastructure/config/detail/static_validator.h"

namespace config {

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
    auto raw = load_config(config_path);
    if (!raw) {
        return std::unexpected(std::vector<domain::ConfigError>{std::move(raw.error())});
    }
    return validate_and_normalize(*raw);
}

std::expected<domain::ResolverSettings, std::vector<domain::ConfigError>> load_and_validate_resolver_settings(
    const std::string& config_path) {
    auto raw = load_config(config_path);
    if (!raw) {
        return std::unexpected(std::vector<domain::ConfigError>{std::move(raw.error())});
    }
    if (auto errors = validate_resolver(*raw); !errors.empty()) {
        return std::unexpected(std::move(errors));
    }
    return normalize_resolver_settings(raw->resolver, raw->bootstrap_dns);
}

std::expected<domain::DriverSettings, domain::ConfigError> load_driver_settings(const std::string& config_path) {
    auto raw = load_config(config_path);
    if (!raw) {
        return std::unexpected(std::move(raw.error()));
    }
    return normalize_driver_settings(raw->drivers);
}

std::expected<std::string, domain::ConfigError> load_redacted_json(const std::string& config_path) {
    auto raw = load_config(config_path);
    if (!raw) {
        return std::unexpected(std::move(raw.error()));
    }
    return redacted_json(std::move(*raw));
}

std::expected<RawResolverView, domain::ConfigError> load_raw_resolver_view(const std::string& config_path) {
    auto raw = load_config(config_path);
    if (!raw) {
        return std::unexpected(std::move(raw.error()));
    }
    return RawResolverView{
        .use_custom_servers = raw->resolver.use_custom_servers,
        .servers = std::move(raw->resolver.servers),
        .strategy = raw->resolver.strategy,
    };
}

}  // namespace config
