#ifndef YADDNSC_DOMAIN_CONFIG_RUNTIME_CONFIG_H
#define YADDNSC_DOMAIN_CONFIG_RUNTIME_CONFIG_H

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "domain/config/dns_config.h"
#include "domain/config/ip_source_kind.h"
#include "domain/dns/record_kind.h"
#include "domain/network/address_policy.h"

/// Domain runtime configuration model.
///
/// Normalised, glaze-free value objects produced by the config adapter
/// (src/infrastructure/config/detail/normalizer + static_validator). Unlike the raw DTO in
/// src/infrastructure/config/detail/config.h, this model contains:
///   - no glz::generic (driver_params is opaque JSON text),
///   - no file-format compatibility fields (resolver is already a server list),
///   - no CLI11 types and no environment probe results.
/// Effective values (e.g. the per-subdomain update interval after applying
/// the domain fallback) are precomputed during normalisation.
namespace domain {

/// Driver loading settings (normalised view of the raw "drivers" section).
struct DriverSettings {
    std::optional<std::filesystem::path> driver_dir{};  ///< Custom driver directory
    bool auto_discover{false};                          ///< Discover all .so files in the directory
    std::vector<std::string> load{};                    ///< Explicit driver names/paths to load
};

/// Normalised DNS resolver settings.
/// `servers` is always non-empty in a valid RuntimeConfig. The normalizer
/// materializes the build-configured default when custom DNS is disabled, so
/// infrastructure never has to infer user intent from an empty list.
struct ResolverSettings {
    std::vector<DnsServer> servers{};                         ///< Normalised server list
    ResolverStrategy strategy{ResolverStrategy::CONCURRENT};  ///< Resolution strategy
    /// Effective bootstrap DNS servers for outbound hostname resolution
    /// (from bootstrap_dns, or /etc/resolv.conf filled in by composition).
    std::vector<DnsServer> bootstrap_servers{};
};

/// Per-subdomain runtime configuration.
struct SubdomainConfig {
    std::string name{};                      ///< Subdomain label (e.g. "www", "@" for apex)
    RecordKind type{};                       ///< DNS record type to update
    std::string interface{};                 ///< Network interface name (INTERFACE source / HTTP bind)
    IpSource ip_source{};                    ///< IP source backend
    std::string ip_source_param{};           ///< IP source parameter (URL, mDNS hostname, ...)
    AddressPolicy address_policy{};          ///< ULA / link-local acceptance rules for AAAA
    std::chrono::seconds update_interval{};  ///< EFFECTIVE interval (subdomain override or domain value)
    std::string driver_params{};             ///< Opaque JSON text for the driver (fields/values preserved)
};

/// Per-domain runtime configuration.
struct DomainConfig {
    std::string name{};                         ///< Domain name (e.g. "example.com")
    std::chrono::seconds update_interval{};     ///< Domain-level update interval
    std::chrono::seconds force_update{};        ///< Force-update interval (0s = disabled)
    std::string driver{};                       ///< Name of the driver plugin to use
    std::vector<SubdomainConfig> subdomains{};  ///< Subdomains to update
};

/// Top-level runtime configuration.
struct RuntimeConfig {
    DriverSettings drivers{};             ///< Driver loading settings
    ResolverSettings resolver{};          ///< DNS resolver settings
    std::vector<DomainConfig> domains{};  ///< Domains to manage
};

}  // namespace domain

#endif  // YADDNSC_DOMAIN_CONFIG_RUNTIME_CONFIG_H
