//
// config — Glaze-free façade for loading validated runtime/diagnostic config slices.
//

#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_LOADER_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_LOADER_H

#include <expected>
#include <string>
#include <vector>

#include "domain/config/dns_config.h"
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"

namespace Config {
struct AppConfig;

/// Glaze-free view of the raw resolver section for diagnostic inspection.
struct RawResolverView {
    bool use_custom_servers{false};
    std::vector<domain::DnsServer> servers{};
    domain::ResolverStrategy strategy{domain::ResolverStrategy::CONCURRENT};
};

/// Orchestrate static validation + normalization on an already-loaded raw
/// config without coupling StaticValidator to Normalizer.
[[nodiscard]] std::expected<domain::RuntimeConfig, std::vector<domain::ConfigError>> validate_and_normalize(
    const AppConfig& raw);

/// Load, statically validate, and normalize a full runtime configuration.
/// @throws ConfigException if the file is missing or cannot be parsed.
[[nodiscard]] std::expected<domain::RuntimeConfig, std::vector<domain::ConfigError>> load_and_validate_runtime_config(
    const std::string& config_path);

/// Load, statically validate, and normalize only the resolver/bootstrap slice.
/// @throws ConfigException if the file is missing or cannot be parsed.
[[nodiscard]] std::expected<domain::ResolverSettings, std::vector<domain::ConfigError>>
load_and_validate_resolver_settings(const std::string& config_path);

/// Load and normalize only the driver-loading slice (for `driver list/info`).
/// @throws ConfigException if the file is missing or cannot be parsed.
[[nodiscard]] domain::DriverSettings load_driver_settings(const std::string& config_path);

/// Load a config file and serialize its credential-redacted JSON form.
/// @throws ConfigException if the file cannot be read, parsed, or serialized.
[[nodiscard]] std::string load_redacted_json(const std::string& config_path);

/// Load the unvalidated raw resolver section for `dns resolver` inspection.
/// @throws ConfigException if the file is missing or cannot be parsed.
[[nodiscard]] RawResolverView load_raw_resolver_view(const std::string& config_path);

}  // namespace Config

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_LOADER_H
