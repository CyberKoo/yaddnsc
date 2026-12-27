//
// Unit tests for config/static_validator.h — validate_static +
// config::Document validate_runtime/normalize_runtime, plus domain::make_fqdn
// (used by the validator for its messages).
//
// Verified:
//   - make_fqdn — correct FQDN construction (apex / empty / deep labels).
//   - validate_static — every static check reports a ConfigError value with
//     the exact legacy ConfigValidator message; all violations are collected
//     in visitation order instead of failing fast.
//   - validate_runtime / normalize_runtime — success promotes a Document into
//     ValidatedRuntimeDocument and normalises it; failure returns all errors.
// =============================================================================

#include "infrastructure/config/detail/static_validator.h"

#include <chrono>
#include <expected>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <yaddnsc/util/format.hpp>

#include "domain/config/dns_config.h"
#include "domain/config/ip_source_kind.h"
#include "domain/config/runtime_config.h"
#include "domain/dns/fqdn.h"
#include "domain/dns/record_kind.h"
#include "domain/error/error.h"
#include "infrastructure/config/detail/config.h"
#include "infrastructure/config/loader.h"
#include "support/fmt.hpp"

#include "min_update_interval.h"

using testing::ElementsAre;
using testing::HasSubstr;

namespace {

using Code = domain::ConfigError::Code;

/// Build a minimal raw AppConfig with one domain and one subdomain.
[[nodiscard]] config::AppConfig make_domain_config(std::string domain_name = "example.com", int update_interval = 300,
                                                   std::string driver_name = "test_driver",
                                                   std::string subdomain_name = "www") {
    return config::AppConfig{
        .drivers = {},
        .resolver = {},
        .domains = {{
            .name = std::move(domain_name),
            .update_interval = update_interval,
            .force_update = 0,
            .driver = std::move(driver_name),
            .subdomains = {{config::SubdomainConfig{
                .name = std::move(subdomain_name),
                .type = domain::RecordKind::A,
                .interface = "",
                .ip_source = domain::IpSource::HTTP,
                .ip_source_param = "https://api.ipify.org",
            }}},
        }},
    };
}

/// Run validate_static over a config built by mutating the minimal default.
template<typename Mutator>
[[nodiscard]] std::vector<domain::ConfigError> validate_with(Mutator mut) {
    auto cfg = make_domain_config();
    mut(cfg);
    return config::validate_static(cfg);
}

}  // anonymous namespace

// ===========================================================================
// domain::make_fqdn
// ===========================================================================

TEST(MakeFqdnTest, SubdomainAndDomain) {
    EXPECT_EQ(domain::make_fqdn("example.com", "www"), "www.example.com");
}

TEST(MakeFqdnTest, ApexSubdomain) {
    EXPECT_EQ(domain::make_fqdn("example.com", "@"), "example.com");
}

TEST(MakeFqdnTest, EmptySubdomain) {
    EXPECT_EQ(domain::make_fqdn("example.com", ""), "example.com");
}

TEST(MakeFqdnTest, DeepSubdomain) {
    EXPECT_EQ(domain::make_fqdn("example.com", "a.b.c"), "a.b.c.example.com");
}

// ===========================================================================
// validate_static — domain-level checks
// ===========================================================================

TEST(StaticValidatorTest, ClassicPortZeroIsRejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{.address = "127.0.0.1", .port = 0}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front().code, Code::INVALID_RESOLVER);
}

// One entry, one finding. A rejected address already describes the whole
// server, so the same entry must not also be reported as a zero-port classic
// endpoint — the user edits one line, not two.
TEST(StaticValidatorTest, InvalidAddressWithZeroPort_ReportsOneError) {
    for (const std::string address : {"not-an-ip", "999.999.999.999", "1.1.1.1:53", "https://[::1"}) {
        const auto errors = validate_with([&address](config::AppConfig& cfg) {
            cfg.resolver.use_custom_servers = true;
            cfg.resolver.servers = {{.address = address, .port = 0}};
        });
        SCOPED_TRACE(address);
        ASSERT_EQ(errors.size(), 1U);
        EXPECT_EQ(errors.front().code, Code::INVALID_RESOLVER);
    }
}

// The zero-port check still stands on its own for a well-formed classic entry.
TEST(StaticValidatorTest, ClassicPortZeroOnValidAddress_ReportsOneError) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{.address = "::1", .port = 0}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front().code, Code::INVALID_RESOLVER);
    EXPECT_EQ(errors.front().message, "Classic DNS port must not be zero");
}

TEST(StaticValidatorTest, DoTRejectsIgnoredUriComponents) {
    for (const std::string address : {"tls://dns.test/", "tls://dns.test/path", "tls://dns.test?", "tls://dns.test?q=1",
                                      "tls://dns.test#fragment"}) {
        const auto errors = validate_with([&address](config::AppConfig& cfg) {
            cfg.resolver.use_custom_servers = true;
            cfg.resolver.servers = {{.address = address, .port = 853}};
        });
        ASSERT_EQ(errors.size(), 1U) << address;
        EXPECT_EQ(errors.front().code, Code::INVALID_RESOLVER);
    }
}

TEST(StaticValidatorTest, ValidConfig_NoErrors) {
    EXPECT_TRUE(config::validate_static(make_domain_config()).empty());
}

TEST(StaticValidatorTest, NoDomains) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.domains.clear(); });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::EMPTY_DOMAINS);
    EXPECT_EQ(errors[0].message, "Config must define at least one domain");
}

TEST(StaticValidatorTest, EmptyDomainName) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.domains[0].name = ""; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::EMPTY_DOMAIN_NAME);
    EXPECT_EQ(errors[0].message, "Domain name must not be empty");
}

TEST(StaticValidatorTest, NoSubdomains) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.domains[0].subdomains.clear(); });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::EMPTY_SUBDOMAINS);
    EXPECT_EQ(errors[0].message, "Domain 'example.com' must have at least one subdomain");
}

TEST(StaticValidatorTest, UpdateIntervalBelowMinimum) {
    const auto errors =
        validate_with([](config::AppConfig& cfg) { cfg.domains[0].update_interval = YADDNSC_MIN_UPDATE_INTERVAL - 1; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::UPDATE_INTERVAL_LOW);
    EXPECT_EQ(errors[0].message,
              fmt::format("Update interval too low for domain example.com ({}), minimal interval: {}",
                          YADDNSC_MIN_UPDATE_INTERVAL - 1, YADDNSC_MIN_UPDATE_INTERVAL));
}

TEST(StaticValidatorTest, UpdateIntervalAtMinimum_NoErrors) {
    const auto errors =
        validate_with([](config::AppConfig& cfg) { cfg.domains[0].update_interval = YADDNSC_MIN_UPDATE_INTERVAL; });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, ForceUpdateSmallerThanInterval) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.domains[0].force_update = 30; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::FORCE_UPDATE_CONFLICT);
    EXPECT_EQ(errors[0].message,
              "Force update interval for domain example.com must not be smaller than the update interval (300)");
}

TEST(StaticValidatorTest, ForceUpdateNegative) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.domains[0].force_update = -5; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::FORCE_UPDATE_CONFLICT);
    EXPECT_EQ(errors[0].message,
              "Field 'force_update' for domain example.com must not be negative (got -5, 0 disables it)");
}

TEST(StaticValidatorTest, ForceUpdateDisabled_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.domains[0].force_update = 0; });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, ForceUpdateGreaterThanInterval_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.domains[0].force_update = 600; });
    EXPECT_TRUE(errors.empty());
}

// ===========================================================================
// validate_static — subdomain-level checks
// ===========================================================================

TEST(StaticValidatorTest, EmptySubdomainName) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.domains[0].subdomains[0].name = ""; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::EMPTY_SUBDOMAIN_NAME);
    EXPECT_EQ(errors[0].message, "Subdomain name must not be empty in domain 'example.com'");
}

TEST(StaticValidatorTest, SubdomainIntervalBelowMinimum) {
    const auto errors = validate_with(
        [](config::AppConfig& cfg) { cfg.domains[0].subdomains[0].update_interval = YADDNSC_MIN_UPDATE_INTERVAL - 1; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::UPDATE_INTERVAL_LOW);
    EXPECT_EQ(errors[0].message,
              fmt::format("Update interval too low for subdomain www.example.com ({}), minimal interval: {}",
                          YADDNSC_MIN_UPDATE_INTERVAL - 1, YADDNSC_MIN_UPDATE_INTERVAL));
}

TEST(StaticValidatorTest, SubdomainIntervalAtMinimum_NoErrors) {
    const auto errors = validate_with(
        [](config::AppConfig& cfg) { cfg.domains[0].subdomains[0].update_interval = YADDNSC_MIN_UPDATE_INTERVAL; });
    EXPECT_TRUE(errors.empty());
}

// ===========================================================================
// validate_static — IP source checks
// ===========================================================================

TEST(StaticValidatorTest, InterfaceSource_WithInterface_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        auto& sub = cfg.domains[0].subdomains[0];
        sub.ip_source = domain::IpSource::INTERFACE;
        sub.interface = "eth0";
        sub.ip_source_param = "";
    });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, InterfaceSource_EmptyInterface) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        auto& sub = cfg.domains[0].subdomains[0];
        sub.ip_source = domain::IpSource::INTERFACE;
        sub.interface = "";
        sub.ip_source_param = "";
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::MISSING_INTERFACE);
    EXPECT_EQ(errors[0].message, "Subdomain www.example.com uses interface IP source but 'interface' field is empty");
}

TEST(StaticValidatorTest, HttpSource_EmptyParam) {
    const auto errors =
        validate_with([](config::AppConfig& cfg) { cfg.domains[0].subdomains[0].ip_source_param = ""; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::EMPTY_IP_SOURCE_PARAM);
    EXPECT_EQ(errors[0].message, "Subdomain www.example.com uses HTTP IP source but ip_source_param is empty");
}

TEST(StaticValidatorTest, HttpSource_InvalidUrl) {
    const auto errors =
        validate_with([](config::AppConfig& cfg) { cfg.domains[0].subdomains[0].ip_source_param = "not-a-url"; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_IP_SOURCE_URL);
    EXPECT_THAT(errors[0].message, HasSubstr("Subdomain www.example.com has invalid ip_source_param 'not-a-url': "));
}

TEST(StaticValidatorTest, HttpSource_MissingHost) {
    const auto errors = validate_with(
        [](config::AppConfig& cfg) { cfg.domains[0].subdomains[0].ip_source_param = "http://:8080/path"; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_IP_SOURCE_URL);
}

TEST(StaticValidatorTest, MdnsSource_ValidLocalDomain_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        auto& sub = cfg.domains[0].subdomains[0];
        sub.ip_source = domain::IpSource::MDNS;
        sub.ip_source_param = "printer.local";
    });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, MdnsSource_TrailingDot_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        auto& sub = cfg.domains[0].subdomains[0];
        sub.type = domain::RecordKind::AAAA;
        sub.ip_source = domain::IpSource::MDNS;
        sub.ip_source_param = "printer.local.";
    });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, MdnsSource_EmptyParam) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        auto& sub = cfg.domains[0].subdomains[0];
        sub.ip_source = domain::IpSource::MDNS;
        sub.ip_source_param = "";
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::EMPTY_IP_SOURCE_PARAM);
    EXPECT_EQ(errors[0].message, "Subdomain www.example.com uses mDNS IP source but ip_source_param is empty");
}

TEST(StaticValidatorTest, MdnsSource_InvalidDomain) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        auto& sub = cfg.domains[0].subdomains[0];
        sub.ip_source = domain::IpSource::MDNS;
        sub.ip_source_param = "not valid .local";
    });
    ASSERT_GE(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_MDNS_NAME);
    EXPECT_EQ(errors[0].message,
              "Subdomain www.example.com has invalid domain name 'not valid .local' for mDNS IP source");
}

TEST(StaticValidatorTest, MdnsSource_NonLocalSuffix) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        auto& sub = cfg.domains[0].subdomains[0];
        sub.ip_source = domain::IpSource::MDNS;
        sub.ip_source_param = "printer.example.com";
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::MDNS_NOT_LOCAL);
    EXPECT_EQ(errors[0].message,
              "Subdomain www.example.com uses mDNS IP source but domain 'printer.example.com' does not end with "
              "'.local' (RFC 6762)");
}

TEST(StaticValidatorTest, MdnsSource_TxtType) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        auto& sub = cfg.domains[0].subdomains[0];
        sub.type = domain::RecordKind::TXT;
        sub.ip_source = domain::IpSource::MDNS;
        sub.ip_source_param = "printer.local";
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::MDNS_BAD_RECORD_TYPE);
    EXPECT_EQ(errors[0].message, "Subdomain www.example.com uses mDNS IP source but type must be 'a' or 'aaaa'");
}

// ===========================================================================
// validate_static — resolver checks
// ===========================================================================

TEST(StaticValidatorTest, ResolverDoH_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{.address = "https://dns.cloudflare.com/dns-query", .port = 443}};
    });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, ResolverDoT_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{.address = "tls://1.1.1.1:853", .port = 853}};
    });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, ResolverIPv4_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"1.1.1.1", 53}};
    });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, ResolverInvalidIPv4) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"999.999.999.999", 53}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_EQ(errors[0].message, "Invalid resolver address 999.999.999.999");
}

// An IPv6 classic resolver is a legal endpoint. Both spellings must pass:
// the bare form ("2606:4700:4700::1111") and the RFC 3986 IP-literal form
// ("[2606:4700:4700::1111]"), whose brackets are URI syntax rather than part
// of the address.
TEST(StaticValidatorTest, ResolverBareIPv6_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"2606:4700:4700::1111", 53}};
    });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, ResolverBracketedIPv6_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"[2606:4700:4700::1111]", 53}};
    });
    EXPECT_TRUE(errors.empty());
}

// A classic resolver always dials DnsServer::port, so a port written into the
// authority would be dropped without a word and the query would reach a
// different endpoint than the one configured. Reject it and name the field
// that is actually honoured.
TEST(StaticValidatorTest, ResolverAddressWithPort_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"1.1.1.1:5353", 5353}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_THAT(errors[0].message, HasSubstr(R"(set "port" on the server entry instead)"));
}

TEST(StaticValidatorTest, ResolverBracketedIPv6WithPort_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"[2606:4700:4700::1111]:53", 53}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_THAT(errors[0].message, HasSubstr(R"(set "port" on the server entry instead)"));
}

// A scheme other than "https" (DoH) or "tls" (DoT) has no resolver backend:
// the factory throws std::invalid_argument for it, which escapes validation
// and surfaces as an unhandled exception on the run path. It must be a
// collected config error here instead.
TEST(StaticValidatorTest, ResolverUnknownScheme_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"ftp://1.1.1.1", 53}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_THAT(errors[0].message, HasSubstr(R"(unsupported scheme "ftp")"));
}

// http is not a resolver backend either (only DoH over https is). The error
// must name the scheme, not point at the port field — the port here is only
// the well-known default the parser filled in.
TEST(StaticValidatorTest, ResolverHttpScheme_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"http://1.1.1.1", 53}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_THAT(errors[0].message, HasSubstr(R"(unsupported scheme "http")"));
}

// A classic resolver dials the host and DnsServer::port only, so a path or
// query written into the address would be dropped without a word.
TEST(StaticValidatorTest, ResolverAddressWithPath_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"1.1.1.1/extra", 53}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_THAT(errors[0].message, HasSubstr("path or query"));
}

TEST(StaticValidatorTest, ResolverAddressWithQuery_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"1.1.1.1?x=1", 53}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_THAT(errors[0].message, HasSubstr("path or query"));
}

// A bracketed authority that is not a valid IPv6 literal is a malformed URI,
// not a bad IP literal — it keeps the Uri-specific diagnostic.
TEST(StaticValidatorTest, ResolverBracketedGarbage_MalformedNotInvalidLiteral) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"[not-an-address]", 53}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_THAT(errors[0].message, HasSubstr("Malformed resolver address"));
}

TEST(StaticValidatorTest, ResolverHostnameAddress) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{"resolver.example.com", 53}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_EQ(errors[0].message, "Invalid resolver address resolver.example.com");
}

TEST(StaticValidatorTest, ResolverDoHEmptyHost) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{.address = "https:///dns-query", .port = 443}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_EQ(errors[0].message,
              R"(Malformed resolver address "https:///dns-query": authority present but host is empty)");
}

TEST(StaticValidatorTest, ResolverDoTPortZero) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {{.address = "tls://1.1.1.1:0", .port = 853}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::INVALID_RESOLVER);
    EXPECT_EQ(errors[0].message, R"(DoH/DoT resolver address "tls://1.1.1.1:0" has port 0)");
}

TEST(StaticValidatorTest, ResolverNotCustom_NotChecked) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = false;
        cfg.resolver.servers = {{"999.999.999.999", 53}};  // ignored: no custom server
    });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, ResolverCustomWithoutServers) {
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;  // no servers configured
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::NO_RESOLVER_SERVERS);
    EXPECT_EQ(errors[0].message, "use_custom_servers is enabled but no custom resolver servers are configured");
}

// ===========================================================================
// validate_static — collect-all semantics
// ===========================================================================

TEST(StaticValidatorTest, CollectsAllErrorsInVisitationOrder) {
    auto cfg = make_domain_config("", 10);   // empty name + low interval
    cfg.domains[0].subdomains[0].name = "";  // empty subdomain name

    const auto errors = config::validate_static(cfg);
    ASSERT_EQ(errors.size(), 3U);
    // Domain checks come before subdomain checks (legacy visitation order).
    EXPECT_EQ(errors[0].code, Code::EMPTY_DOMAIN_NAME);
    EXPECT_EQ(errors[1].code, Code::UPDATE_INTERVAL_LOW);
    EXPECT_EQ(errors[2].code, Code::EMPTY_SUBDOMAIN_NAME);
}

TEST(StaticValidatorTest, MultiDomain_CollectsAcrossDomains) {
    auto cfg = make_domain_config("a.com", 300);
    cfg.domains.push_back(config::DomainConfig{
        .name = "b.com",
        .update_interval = 1,
        .force_update = 0,
        .driver = "test_driver",
        .subdomains = {{
            config::SubdomainConfig{
                .name = "www",
                .type = domain::RecordKind::A,
                .ip_source = domain::IpSource::HTTP,
                .ip_source_param = "https://api.ipify.org",
            },
        }},
    });

    const auto errors = config::validate_static(cfg);
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors[0].code, Code::UPDATE_INTERVAL_LOW);
    EXPECT_THAT(errors[0].message, HasSubstr("b.com"));
}

// ===========================================================================
// config::Document — validate_runtime + normalize_runtime
// ===========================================================================

TEST(StaticValidatorTest, DocumentValidateAndNormalize_Success) {
    const auto validated = config::validate_runtime(config::Document::from_raw(make_domain_config()));
    ASSERT_TRUE(validated.has_value());
    const auto normalized = config::normalize_runtime(*validated);
    EXPECT_TRUE(normalized.warnings.empty());
    ASSERT_EQ(normalized.config.domains.size(), 1U);
    EXPECT_EQ(normalized.config.domains[0].name, "example.com");
    ASSERT_EQ(normalized.config.domains[0].subdomains.size(), 1U);
    // Effective interval: no subdomain override → domain value.
    EXPECT_EQ(normalized.config.domains[0].subdomains[0].update_interval, std::chrono::seconds{300});
}

TEST(StaticValidatorTest, DocumentValidateRuntime_FailureReturnsAllErrors) {
    const auto validated = config::validate_runtime(config::Document::from_raw(make_domain_config("", 10)));
    ASSERT_FALSE(validated.has_value());
    EXPECT_EQ(validated.error().size(), 2U);
    EXPECT_EQ(validated.error().front().code, Code::EMPTY_DOMAIN_NAME);
}

TEST(StaticValidatorTest, DocumentValidateRuntime_RejectsEmptyCustomResolver) {
    auto cfg = make_domain_config();
    cfg.resolver.use_custom_servers = true;

    const auto validated = config::validate_runtime(config::Document::from_raw(std::move(cfg)));

    ASSERT_FALSE(validated.has_value());
    ASSERT_EQ(validated.error().size(), 1U);
    EXPECT_EQ(validated.error().front().code, Code::NO_RESOLVER_SERVERS);
    EXPECT_EQ(validated.error().front().message,
              "use_custom_servers is enabled but no custom resolver servers are configured");
}

TEST(StaticValidatorTest, MovedFromDocument_FailsClosedWithLogicError) {
    auto original = config::Document::from_raw(make_domain_config());
    auto moved_to = std::move(original);
    EXPECT_TRUE(config::validate_runtime(std::move(moved_to)).has_value());
    EXPECT_THROW(
        [[maybe_unused]] const auto view = config::extract_raw_resolver(original),  // NOLINT(bugprone-use-after-move)
        std::logic_error);
}

TEST(StaticValidatorTest, BootstrapDns_ValidIpLiteral_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.bootstrap_dns = "223.5.5.5"; });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, BootstrapDns_ValidIpv6Literal_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.bootstrap_dns = "2606:4700:4700::1111"; });
    EXPECT_TRUE(errors.empty());
}

TEST(StaticValidatorTest, BootstrapDns_Hostname_Rejected) {
    // A hostname here would be circular: bootstrap DNS is what resolves
    // hostnames, so only IP literals are accepted.
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.bootstrap_dns = "dns.example.com"; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front().code, Code::INVALID_BOOTSTRAP_DNS);
    EXPECT_THAT(errors.front().message, HasSubstr("dns.example.com"));
}

// bootstrap_dns is spelled the same way as a resolver address: the bracketed
// RFC 3986 IP-literal form is accepted alongside the bare one, so copying an
// IPv6 endpoint out of a DoH URL does not need hand-editing.
TEST(StaticValidatorTest, BootstrapDns_BracketedIPv6Literal_NoErrors) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.bootstrap_dns = "[2606:4700:4700::1111]"; });
    EXPECT_TRUE(errors.empty());
}

// bootstrap_dns has no port field, so an authority port would be dropped
// without a trace — reject it instead of silently dialling 53.
TEST(StaticValidatorTest, BootstrapDns_WithPort_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.bootstrap_dns = "1.1.1.1:5353"; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front().code, Code::INVALID_BOOTSTRAP_DNS);
    EXPECT_THAT(errors.front().message, HasSubstr("1.1.1.1:5353"));
}

TEST(StaticValidatorTest, BootstrapDns_BracketedIPv6WithPort_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.bootstrap_dns = "[2606:4700:4700::1111]:53"; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front().code, Code::INVALID_BOOTSTRAP_DNS);
}

// bootstrap_dns names a server to send plain DNS to; a DoH URL there is a
// category error even though its host is a valid literal.
TEST(StaticValidatorTest, BootstrapDns_WithScheme_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.bootstrap_dns = "https://1.1.1.1"; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front().code, Code::INVALID_BOOTSTRAP_DNS);
}

// bootstrap_dns is dialled as a bare IP endpoint; a trailing path or query
// has no meaning there and would be normalised away silently.
TEST(StaticValidatorTest, BootstrapDns_WithPath_Rejected) {
    const auto errors = validate_with([](config::AppConfig& cfg) { cfg.bootstrap_dns = "1.1.1.1/extra"; });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front().code, Code::INVALID_BOOTSTRAP_DNS);
    EXPECT_THAT(errors.front().message, HasSubstr("1.1.1.1/extra"));
}

TEST(StaticValidatorTest, MalformedResolverAddress_ReportedNotThrown) {
    // A malformed resolver address (e.g. unterminated IPv6 bracket) is a
    // configuration mistake: it must surface as a collected INVALID_RESOLVER
    // error on every entry path, never as an escaping Uri::parse exception.
    const auto errors = validate_with([](config::AppConfig& cfg) {
        cfg.resolver.use_custom_servers = true;
        cfg.resolver.servers = {domain::DnsServer{"https://[::1", 443}};
    });
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front().code, Code::INVALID_RESOLVER);
    EXPECT_THAT(errors.front().message, HasSubstr("https://[::1"));
}
