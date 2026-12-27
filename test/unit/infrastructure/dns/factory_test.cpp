//
// Unit tests for the coroutine DNS factory — the configured-address →
// backend mapping. No sockets: make_dispatcher only builds the backend
// objects, so address parsing is asserted through what it accepts and what
// it rejects.
//

#include "infrastructure/dns/resolver/factory.h"

#include <algorithm>
#include <expected>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "domain/config/dns_config.h"
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/config/detail/config.h"
#include "infrastructure/config/detail/static_validator.h"
#include "infrastructure/dns/endpoint/endpoint.h"
#include "support/uri/uri.h"

#include "config_cmake.h"

namespace {

[[nodiscard]] domain::ResolverSettings settings_with(std::vector<domain::DnsServer> servers) {
    domain::ResolverSettings settings;
    settings.servers = std::move(servers);
    return settings;
}

/// Build a dispatcher holding a single configured server.
[[nodiscard]] std::expected<std::unique_ptr<dns::Dispatcher>, std::string> build(const domain::DnsServer& server) {
    return dns::make_dispatcher(settings_with({server}), nullptr);
}

TEST(DnsFactoryTest, ParsedEndpointOwnsItsTransportAndEffectivePort) {
    const auto classic = dns::parse_resolver_endpoint({"[::1]", 5353});
    ASSERT_TRUE(classic.has_value());
    const auto* classic_ep = std::get_if<dns::ClassicEndpoint>(&*classic);
    ASSERT_NE(classic_ep, nullptr);
    EXPECT_EQ(classic_ep->port, 5353);
    EXPECT_EQ(classic_ep->address.to_string(), "::1");
    EXPECT_EQ(dns::endpoint_kind_label(*classic), "classic");
    EXPECT_EQ(dns::format_endpoint_for_log(*classic), "::1");

    const auto dot = dns::parse_resolver_endpoint({"tls://dns.test", 53});
    ASSERT_TRUE(dot.has_value());
    const auto* dot_ep = std::get_if<dns::DotEndpoint>(&*dot);
    ASSERT_NE(dot_ep, nullptr);
    EXPECT_EQ(dot_ep->host, "dns.test");
    EXPECT_EQ(dot_ep->port, 853);
    EXPECT_EQ(dns::endpoint_kind_label(*dot), "DoT");
    EXPECT_EQ(dns::format_endpoint_for_log(*dot), "tls://dns.test:853");

    const std::string url = "https://dns.test:8443/dns-query?mode=wire";
    const auto doh = dns::parse_resolver_endpoint({url, 53});
    ASSERT_TRUE(doh.has_value());
    const auto* doh_ep = std::get_if<dns::DohEndpoint>(&*doh);
    ASSERT_NE(doh_ep, nullptr);
    EXPECT_EQ(doh_ep->uri.get_port(), 8443);
    EXPECT_EQ(doh_ep->uri.get_raw_uri(), url);
    EXPECT_EQ(dns::endpoint_kind_label(*doh), "DoH");

#if YADDNSC_HAS_DOQ
    const auto doq = dns::parse_resolver_endpoint({"quic://dns.test", 53});
    ASSERT_TRUE(doq.has_value());
    const auto* doq_ep = std::get_if<dns::DoqEndpoint>(&*doq);
    ASSERT_NE(doq_ep, nullptr);
    EXPECT_EQ(doq_ep->host, "dns.test");
    EXPECT_EQ(doq_ep->port, 853);
    EXPECT_EQ(dns::endpoint_kind_label(*doq), "DoQ");
    EXPECT_EQ(dns::format_endpoint_for_log(*doq), "quic://dns.test:853");

    const auto doq_custom = dns::parse_resolver_endpoint({"quic://dns.test:8853", 53});
    ASSERT_TRUE(doq_custom.has_value());
    const auto* doq_custom_ep = std::get_if<dns::DoqEndpoint>(&*doq_custom);
    ASSERT_NE(doq_custom_ep, nullptr);
    EXPECT_EQ(doq_custom_ep->port, 8853);

    // RFC 9250 §4.1.1: DoQ MUST NOT use UDP port 53.
    const auto doq_port_53 = dns::parse_resolver_endpoint({"quic://dns.test:53", 53});
    EXPECT_FALSE(doq_port_53.has_value());
#else
    const auto doq = dns::parse_resolver_endpoint({"quic://dns.test", 53});
    EXPECT_FALSE(doq.has_value());
#endif
}

TEST(DnsFactoryTest, StaticValidationAndFactoryAgreeOnEndpoints) {
    for (const auto& server : std::vector<domain::DnsServer>{{"1.1.1.1", 53},
                                                             {"[::1]", 53},
                                                             {"::1", 53},
                                                             {"2606:4700:4700::1111", 53},
                                                             {"1.1.1.1:53", 53},
                                                             {"[::1]:53", 53},
                                                             {"1.1.1.1", 0},
                                                             {"1.1.1.1/path", 53},
                                                             {"1.1.1.1?", 53},
                                                             {"1.1.1.1#x", 53},
                                                             {"tls://dns.test", 853},
                                                             {"tls://dns.test:8853", 853},
                                                             {"tls://dns.test/", 853},
                                                             {"tls://dns.test:0", 853},
                                                             {"tls://dns.test?", 853},
                                                             {"tls://dns.test#x", 853},
                                                             {"quic://dns.test", 853},
                                                             {"quic://dns.test:8853", 853},
                                                             {"quic://dns.test/", 853},
                                                             {"quic://dns.test:0", 853},
                                                             {"quic://dns.test?", 853},
                                                             {"quic://dns.test#x", 853},
                                                             {"https://dns.test/dns-query", 53},
                                                             {"https://dns.test", 443},
                                                             {"https://dns.test:0/dns-query", 53},
                                                             {"ftp://dns.test", 53}}) {
        SCOPED_TRACE(server.address);
        config::AppConfig raw;
        raw.resolver.use_custom_servers = true;
        raw.resolver.servers = {server};
        const auto errors = config::validate_static(raw);
        const bool rejected = std::ranges::any_of(
            errors, [](const auto& error) { return error.code == domain::ConfigError::Code::INVALID_RESOLVER; });
        const bool factory_rejected = !build(server).has_value();
        EXPECT_EQ(rejected, factory_rejected);
    }
}

TEST(DnsFactoryTest, DirectFactoryRejectsZeroPortsAndIgnoredComponents) {
    for (const auto& server : std::vector<domain::DnsServer>{{"127.0.0.1", 0},
                                                             {"127.0.0.1:53", 53},
                                                             {"127.0.0.1?", 53},
                                                             {"tls://dns.test:0", 853},
                                                             {"tls://dns.test/", 853},
                                                             {"tls://dns.test/path", 853},
                                                             {"tls://dns.test?", 853},
                                                             {"tls://dns.test#fragment", 853}}) {
        EXPECT_FALSE(build(server).has_value());
    }
    EXPECT_TRUE(build({"tls://dns.test", 853}).has_value());
}

// The factory carries no port fallback of its own any more: a "tls" endpoint
// written without a port is completed by Uri's well-known port map. This pins
// that contract, so losing the "tls" entry there fails here instead of the
// resolver dialling port 0 in production.
TEST(DnsFactoryTest, DotWithoutExplicitPort_UsesTheWellKnownTlsPort) {
    const auto uri = support::Uri::parse("tls://dns.test");
    ASSERT_TRUE(uri.has_value());
    EXPECT_EQ(uri->get_port(), 853);
    EXPECT_TRUE(build({"tls://dns.test", 853}).has_value());
}

TEST(DnsFactoryTest, ClassicIPv4_BuildsBackend) {
    EXPECT_TRUE(build({.address = "1.1.1.1", .port = 53}).has_value());
}

// Regression: the factory used to read the host through get_host_literal(),
// which brackets IPv6 for URL building. "[2606:4700:4700::1111]" then
// reached inet_pton with its brackets and the valid address was rejected as
// "not an IP literal", aborting `yaddnsc run` with an unhandled exception.
TEST(DnsFactoryTest, ClassicBareIPv6_BuildsBackend) {
    EXPECT_TRUE(build({.address = "2606:4700:4700::1111", .port = 53}).has_value());
}

TEST(DnsFactoryTest, ClassicBracketedIPv6_BuildsBackend) {
    EXPECT_TRUE(build({.address = "[2606:4700:4700::1111]", .port = 53}).has_value());
}

TEST(DnsFactoryTest, ClassicLoopbackIPv6_BuildsBackend) {
    EXPECT_TRUE(build({.address = "::1", .port = 53}).has_value());
}

TEST(DnsFactoryTest, ClassicHostname_Rejected) {
    EXPECT_FALSE(build({.address = "resolver.example.com", .port = 53}).has_value());
}

TEST(DnsFactoryTest, UnknownSchema_Rejected) {
    EXPECT_FALSE(build({.address = "ftp://1.1.1.1", .port = 53}).has_value());
}

// The DoH grammar (https, nonempty host, nonzero port) lives in the endpoint
// module alone; the resolver consumes its result instead of re-checking it.
TEST(DnsFactoryTest, RejectsNonHttpsDoHEndpoints) {
    for (const auto& address : {"http://dns.test/dns-query", "https://dns.test:0/dns-query"}) {
        SCOPED_TRACE(address);
        const auto endpoint = dns::parse_resolver_endpoint({address, 53});
        EXPECT_FALSE(endpoint.has_value());
        EXPECT_FALSE(build({.address = address, .port = 53}).has_value());
    }
    // An empty host is rejected the same way.
    const auto endpoint = dns::parse_resolver_endpoint({"https:///dns-query", 53});
    EXPECT_FALSE(endpoint.has_value());
}

TEST(DnsFactoryTest, EmptyServerList_Rejected) {
    EXPECT_FALSE(dns::make_dispatcher(settings_with({}), nullptr).has_value());
}

TEST(DnsFactoryTest, BackendPerConfiguredServer) {
    const auto dispatcher = dns::make_dispatcher(
        settings_with({{"1.1.1.1", 53}, {"2606:4700:4700::1111", 53}, {"[2606:4700:4700::1111]", 53}}), nullptr);
    ASSERT_TRUE(dispatcher.has_value());
    ASSERT_NE(*dispatcher, nullptr);
    EXPECT_EQ((*dispatcher)->size(), 3U);
    EXPECT_EQ((*dispatcher)->backend_id(0), 1U);
    EXPECT_EQ((*dispatcher)->backend_id(2), 3U);
}

TEST(DnsFactoryTest, PreParsedEndpointsBuildDispatcherWithoutReparsing) {
    const std::vector<domain::DnsServer> servers{{"1.1.1.1", 53}, {"tls://dns.test", 853}};
    const auto endpoints = dns::parse_resolver_endpoints(servers);
    ASSERT_TRUE(endpoints.has_value());
    ASSERT_EQ(endpoints->size(), 2U);

    const auto dispatcher = dns::make_dispatcher(*endpoints, domain::ResolverStrategy::FALLBACK, {});
    ASSERT_TRUE(dispatcher.has_value());
    EXPECT_EQ((*dispatcher)->size(), 2U);
    EXPECT_EQ((*dispatcher)->strategy(), domain::ResolverStrategy::FALLBACK);
}

}  // namespace
