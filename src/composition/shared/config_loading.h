#ifndef YADDNSC_COMPOSITION_SHARED_CONFIG_LOADING_H
#define YADDNSC_COMPOSITION_SHARED_CONFIG_LOADING_H

#include <expected>
#include <string>
#include <vector>

#include "domain/config/runtime_config.h"
#include "domain/error/error.h"

namespace composition::detail {

/// Fill in the effective bootstrap DNS server list: the configured
/// `bootstrap_dns` wins; otherwise fall back to `/etc/resolv.conf` nameservers.
void fill_bootstrap_servers(domain::ResolverSettings& resolver);

/// Load, validate, and normalize a full runtime configuration for a composition path,
/// emitting any normalization warnings and resolving bootstrap fallbacks.
/// Call on the main thread before `coro::run`.
[[nodiscard]] std::expected<domain::RuntimeConfig, std::vector<domain::ConfigError>> load_runtime_config(
    const std::string& path);

/// Load, validate, and normalize only the resolver configuration slice (for one-shot DNS diagnostics).
/// Call on the main thread before `coro::run`.
[[nodiscard]] std::expected<domain::ResolverSettings, std::vector<domain::ConfigError>> load_resolver_config(
    const std::string& path);

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_CONFIG_LOADING_H
