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
#include <vector>

#include <gtest/gtest.h>

#include "domain/config/dns_config.h"
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/config/config.h"
#include "infrastructure/config/static_validator.h"
#include "infrastructure/dns/endpoint/endpoint.h"
#include "infrastructure/uri/uri.h"

#include "config_cmake.h"

namespace {

[[nodiscard]] domain::ResolverSettings settings_with(std::vector<domain::DnsServer> servers) {
    domain::ResolverSettings settings;
    settings.servers = std::move(servers);
    return settings;
}

/// Build a dispatcher holding a single configured server.
[[nodiscard]] std::unique_ptr<dns::Dispatcher> build(const domain::DnsServer& server) {
    return dns::make_dispatcher(settings_with({server}), {}, nullptr);
}

TEST(DnsFactoryTest, ParsedEndpointOwnsItsTransportAndEffectivePort) {
    const auto classic = dns::parse_resolver_endpoint({"[::1]", 5353});
    ASSERT_TRUE(classic.has_value());
    EXPECT_EQ(classic->kind, dns::ResolverEndpoint::Kind::CLASSIC);
    EXPECT_EQ(classic->port, 5353);
    EXPECT_EQ(classic->uri.get_host(), "::1");
    ASSERT_TRUE(classic->literal.has_value());
    EXPECT_EQ(classic->literal->to_string(), "::1");

    const auto dot = dns::parse_resolver_endpoint({"tls://dns.test", 53});
    ASSERT_TRUE(dot.has_value());
    EXPECT_EQ(dot->kind, dns::ResolverEndpoint::Kind::DOT);
    EXPECT_EQ(dot->port, 853);

    const std::string url = "https://dns.test:8443/dns-query?mode=wire";
    const auto doh = dns::parse_resolver_endpoint({url, 53});
    ASSERT_TRUE(doh.has_value());
    EXPECT_EQ(doh->kind, dns::ResolverEndpoint::Kind::DOH);
    EXPECT_EQ(doh->port, 8443);
    EXPECT_EQ(doh->uri.get_raw_uri(), url);

#if YADDNSC_HAS_DOQ
    const auto doq = dns::parse_resolver_endpoint({"quic://dns.test", 53});
    ASSERT_TRUE(doq.has_value());
    EXPECT_EQ(doq->kind, dns::ResolverEndpoint::Kind::DOQ);
    EXPECT_EQ(doq->port, 853);

    const auto doq_custom = dns::parse_resolver_endpoint({"quic://dns.test:8853", 53});
    ASSERT_TRUE(doq_custom.has_value());
    EXPECT_EQ(doq_custom->kind, dns::ResolverEndpoint::Kind::DOQ);
    EXPECT_EQ(doq_custom->port, 8853);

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
        Config::AppConfig raw;
        raw.resolver.use_custom_servers = true;
        raw.resolver.servers = {server};
        const auto errors = Config::validate_static(raw);
        const bool rejected = std::ranges::any_of(
            errors, [](const auto& error) { return error.code == domain::ConfigError::Code::INVALID_RESOLVER; });
        bool factory_rejected = false;
        try {
            [[maybe_unused]] const auto dispatcher = build(server);
        } catch (const std::invalid_argument&) {
            factory_rejected = true;
        }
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
        EXPECT_THROW({ [[maybe_unused]] const auto dispatcher = build(server); }, std::invalid_argument);
    }
    EXPECT_NO_THROW({ [[maybe_unused]] const auto dispatcher = build({"tls://dns.test", 853}); });
}

// The factory carries no port fallback of its own any more: a "tls" endpoint
// written without a port is completed by Uri's well-known port map. This pins
// that contract, so losing the "tls" entry there fails here instead of the
// resolver dialling port 0 in production.
TEST(DnsFactoryTest, DotWithoutExplicitPort_UsesTheWellKnownTlsPort) {
    const auto uri = Uri::parse("tls://dns.test");
    ASSERT_TRUE(uri.has_value());
    EXPECT_EQ(uri->get_port(), 853);
    EXPECT_NO_THROW({ [[maybe_unused]] const auto dispatcher = build({"tls://dns.test", 853}); });
}

TEST(DnsFactoryTest, ClassicIPv4_BuildsBackend) {
    EXPECT_NO_THROW({ [[maybe_unused]] auto dispatcher = build({.address = "1.1.1.1", .port = 53}); });
}

// Regression: the factory used to read the host through get_host_literal(),
// which brackets IPv6 for URL building. "[2606:4700:4700::1111]" then
// reached inet_pton with its brackets and the valid address was rejected as
// "not an IP literal", aborting `yaddnsc run` with an unhandled exception.
TEST(DnsFactoryTest, ClassicBareIPv6_BuildsBackend) {
    EXPECT_NO_THROW({ [[maybe_unused]] auto dispatcher = build({.address = "2606:4700:4700::1111", .port = 53}); });
}

TEST(DnsFactoryTest, ClassicBracketedIPv6_BuildsBackend) {
    EXPECT_NO_THROW({ [[maybe_unused]] auto dispatcher = build({.address = "[2606:4700:4700::1111]", .port = 53}); });
}

TEST(DnsFactoryTest, ClassicLoopbackIPv6_BuildsBackend) {
    EXPECT_NO_THROW({ [[maybe_unused]] auto dispatcher = build({.address = "::1", .port = 53}); });
}

TEST(DnsFactoryTest, ClassicHostname_Throws) {
    EXPECT_THROW(
        { [[maybe_unused]] auto dispatcher = build({.address = "resolver.example.com", .port = 53}); },
        std::invalid_argument);
}

TEST(DnsFactoryTest, UnknownSchema_Throws) {
    EXPECT_THROW(
        { [[maybe_unused]] auto dispatcher = build({.address = "ftp://1.1.1.1", .port = 53}); }, std::invalid_argument);
}

// The DoH grammar (https, nonempty host, nonzero port) lives in the endpoint
// module alone; the resolver consumes its result instead of re-checking it.
TEST(DnsFactoryTest, RejectsNonHttpsDoHEndpoints) {
    for (const auto& address : {"http://dns.test/dns-query", "https://dns.test:0/dns-query"}) {
        SCOPED_TRACE(address);
        const auto endpoint = dns::parse_resolver_endpoint({address, 53});
        EXPECT_FALSE(endpoint.has_value());
        EXPECT_THROW(
            { [[maybe_unused]] auto dispatcher = build({.address = address, .port = 53}); }, std::invalid_argument);
    }
    // An empty host is rejected the same way.
    const auto endpoint = dns::parse_resolver_endpoint({"https:///dns-query", 53});
    EXPECT_FALSE(endpoint.has_value());
}

TEST(DnsFactoryTest, EmptyServerList_Throws) {
    EXPECT_THROW(
        { [[maybe_unused]] auto dispatcher = dns::make_dispatcher(settings_with({}), {}, nullptr); },
        std::invalid_argument);
}

TEST(DnsFactoryTest, BackendPerConfiguredServer) {
    const auto dispatcher = dns::make_dispatcher(
        settings_with({{"1.1.1.1", 53}, {"2606:4700:4700::1111", 53}, {"[2606:4700:4700::1111]", 53}}), {}, nullptr);
    ASSERT_NE(dispatcher, nullptr);
    EXPECT_EQ(dispatcher->size(), 3U);
}

}  // namespace
