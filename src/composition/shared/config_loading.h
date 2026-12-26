#ifndef YADDNSC_COMPOSITION_SHARED_CONFIG_LOADING_H
#define YADDNSC_COMPOSITION_SHARED_CONFIG_LOADING_H

#include <expected>
#include <span>
#include <string>
#include <vector>

#include "domain/config/runtime_config.h"
#include "domain/error/error.h"

namespace composition::detail {

/// Fill in the effective bootstrap DNS server list: the configured
/// `bootstrap_dns` wins; otherwise fall back to `/etc/resolv.conf` nameservers.
void fill_bootstrap_servers(domain::ResolverSettings& resolver);

/// Load exactly one validated runtime configuration for a composition path.
/// Call on the main thread before `coro::run`.
[[nodiscard]] std::expected<domain::RuntimeConfig, std::vector<domain::ConfigError>> load_runtime_config(
    const std::string& path);

/// Load and validate only the resolver configuration slice (for one-shot DNS diagnostics).
/// Call on the main thread before `coro::run`.
[[nodiscard]] std::expected<domain::ResolverSettings, std::vector<domain::ConfigError>> load_resolver_config(
    const std::string& path);

/// Extract the human-readable messages from collected validation errors.
[[nodiscard]] std::vector<std::string> collect_config_error_messages(std::span<const domain::ConfigError> errors);

/// Join every collected validation error into one newline-delimited message.
[[nodiscard]] std::string format_config_errors(std::span<const domain::ConfigError> errors);

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_CONFIG_LOADING_H
