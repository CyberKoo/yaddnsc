#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_DETAIL_NORMALIZER_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_DETAIL_NORMALIZER_H

#include <string>
#include <string_view>
#include <vector>

#include "domain/config/runtime_config.h"

namespace config {
struct AppConfig;
struct DriverConfig;
struct ResolverConfig;

/// Result of pure configuration normalization: normalized runtime configuration
/// plus any non-fatal deprecation/defaulting warnings for the caller to log.
struct NormalizedConfig {
    domain::RuntimeConfig config{};
    std::vector<std::string> warnings{};
};

/// Normalize only the driver or resolver slices for diagnostic commands.
[[nodiscard]] auto normalize_driver_settings(const DriverConfig& raw) -> domain::DriverSettings;
[[nodiscard]] auto normalize_resolver_settings(const ResolverConfig& raw, std::string_view bootstrap_dns)
    -> domain::ResolverSettings;

/// Purely map a raw AppConfig (as parsed from JSON) to the normalized runtime
/// configuration and collect any fallback warnings without performing I/O or
/// logging side effects.
///
/// Normalization rules:
///  - Custom resolver servers are copied into the runtime settings; disabled
///    custom DNS is materialized as the configured built-in default server.
///  - Subdomainconfig::update_interval carries the effective value
///    (subdomain override if > 0, else the domain-level interval).
///  - driver_params is dumped to opaque JSON text ("{}" when unset).
///  - A missing subdomain record type or ip_source falls back to A / INTERFACE
///    and appends a warning.
[[nodiscard]] auto normalize_with_warnings(const AppConfig& raw) -> NormalizedConfig;

/// Pure convenience wrapper returning only the normalized runtime configuration.
[[nodiscard]] auto normalize(const AppConfig& raw) -> domain::RuntimeConfig;

}  // namespace config

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_DETAIL_NORMALIZER_H
