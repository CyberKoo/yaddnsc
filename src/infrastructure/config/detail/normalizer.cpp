#include "normalizer.h"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <glaze/glaze.hpp>
#include <glaze/json/generic.hpp>
#include <yaddnsc/util/format.hpp>

#include "domain/config/dns_config.h"  // IWYU pragma: keep — push_back({…}) constructs domain::DnsServer; clangd sees no spelled use
#include "domain/config/ip_source_kind.h"
#include "domain/dns/record_kind.h"
#include "infrastructure/config/detail/bootstrap_dns.h"
#include "infrastructure/config/detail/config.h"
#include "support/fmt.hpp"

#include "resolver_config.h"

namespace config {

auto normalize_driver_settings(const DriverConfig& raw) -> domain::DriverSettings {
    domain::DriverSettings settings;
    settings.driver_dir = raw.driver_dir.transform([](const std::string& dir) { return std::filesystem::path{dir}; });
    settings.auto_discover = raw.auto_discover;
    settings.load = raw.load;
    return settings;
}

auto normalize_resolver_settings(const ResolverConfig& raw, const std::string_view bootstrap_dns)
    -> domain::ResolverSettings {
    domain::ResolverSettings settings;
    settings.strategy = raw.strategy;

    if (raw.use_custom_servers) {
        settings.servers = raw.servers;
    } else {
        settings.servers.push_back({YADDNSC_DEFAULT_DNS_SERVER, YADDNSC_DEFAULT_DNS_PORT});
    }
    if (!bootstrap_dns.empty()) {
        auto parsed = resolve_bootstrap_dns(bootstrap_dns);
        if (parsed.valid && !parsed.address.empty()) {
            settings.bootstrap_servers.push_back({std::move(parsed.address), YADDNSC_DEFAULT_DNS_PORT});
        }
    }
    return settings;
}

namespace {
auto normalize_subdomain(const SubdomainConfig& raw, int domain_interval, std::vector<std::string>& warnings)
    -> domain::SubdomainConfig {
    if (!raw.type.has_value()) {
        warnings.push_back(
            fmt::format("Subdomain \"{}\" has no record type configured, treating it as an A record", raw.name));
    }
    if (!raw.ip_source.has_value()) {
        warnings.push_back(
            fmt::format(R"(Subdomain "{}" has no ip_source configured, defaulting to "interface")", raw.name));
    }
    return {
        .name = raw.name,
        .type = raw.type.value_or(domain::RecordKind::A),
        .interface = raw.interface,
        .ip_source = raw.ip_source.value_or(domain::IpSource::INTERFACE),
        .ip_source_param = raw.ip_source_param,
        .address_policy = {.allow_ula = raw.allow_ula, .allow_local_link = raw.allow_local_link},
        .update_interval = std::chrono::seconds{raw.update_interval > 0 ? raw.update_interval : domain_interval},
        // An unset driver_params arrives as glz::generic null (either the
        // key is absent or explicitly null); the driver must receive "{}".
        .driver_params = raw.driver_params.is_null() ? "{}" : raw.driver_params.dump().value_or("{}"),
    };
}

auto normalize_domain(const DomainConfig& raw, std::vector<std::string>& warnings) -> domain::DomainConfig {
    domain::DomainConfig domain_config{
        .name = raw.name,
        .update_interval = std::chrono::seconds{raw.update_interval},
        .force_update = std::chrono::seconds{raw.force_update},
        .driver = raw.driver,
        .subdomains = {},
    };
    domain_config.subdomains.reserve(raw.subdomains.size());
    for (const auto& subdomain : raw.subdomains) {
        domain_config.subdomains.push_back(normalize_subdomain(subdomain, raw.update_interval, warnings));
    }
    return domain_config;
}
}  // namespace

auto normalize_with_warnings(const AppConfig& raw) -> NormalizedConfig {
    NormalizedConfig result;
    result.config.drivers = normalize_driver_settings(raw.drivers);
    result.config.resolver = normalize_resolver_settings(raw.resolver, raw.bootstrap_dns);

    result.config.domains.reserve(raw.domains.size());
    for (const auto& domain_config : raw.domains) {
        result.config.domains.push_back(normalize_domain(domain_config, result.warnings));
    }
    return result;
}

auto normalize(const AppConfig& raw) -> domain::RuntimeConfig {
    return normalize_with_warnings(raw).config;
}

}  // namespace config
