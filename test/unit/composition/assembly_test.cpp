//
// Unit tests for the shared composition recipes (src/composition/shared/).
//
// The helpers here are value-level: error joining, the two option bundles the
// commands hand to their adapters, and the bootstrap-server short circuit. They take their inputs by value, so every
// case below is pure in-memory logic — no sockets, no files, no plugin loading.
//
// Deliberately not exercised (see the coverage report for the reasons):
//   - make_default_tls_context(): OpenSSL CA discovery and bundle load are real
//     filesystem I/O, and its failure branch additionally needs a host with no
//     usable trust store.
//   - fill_bootstrap_servers() on an empty list: the fallback parses
//     /etc/resolv.conf.
//   - load_runtime_config() / load_catalog(): they read a configuration file
//     and dlopen driver plugins; both belong in the component suite.
// =============================================================================

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "application/ports/network_interfaces.h"
#include "composition/shared/config_error_format.h"
#include "composition/shared/config_loading.h"
#include "composition/shared/driver_assembly.h"
#include "composition/shared/network_assembly.h"
#include "composition/shared/policy.h"
#include "composition/shared/runtime_assembly.h"
#include "domain/config/dns_config.h"
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "infrastructure/dns/endpoint/policy.h"
#include "infrastructure/dns/resolver/dispatcher.h"  // IWYU pragma: keep — complete type required for unique_ptr<dns::Dispatcher> destruction
#include "infrastructure/http/types.h"

#include "version.h"

// ===========================================================================
//  format_config_errors — collect-all validation reporting
// ===========================================================================

TEST(CompositionAssembly, FormatConfigErrors_NoErrorsJoinsToNothing) {
    const std::vector<domain::ConfigError> errors;
    EXPECT_TRUE(composition::detail::format_config_errors(errors).empty());
}

TEST(CompositionAssembly, FormatConfigErrors_SingleErrorHasNoSeparator) {
    const std::vector<domain::ConfigError> errors{{domain::ConfigError::Code::EMPTY_DOMAINS, "no domains configured"}};
    EXPECT_EQ(composition::detail::format_config_errors(errors), "no domains configured");
}

TEST(CompositionAssembly, FormatConfigErrors_EveryErrorIsReportedOnItsOwnLine) {
    // One command reports all problems, so the join must not drop or reorder
    // entries: the caller sees them in validation order.
    const std::vector<domain::ConfigError> errors{
        {domain::ConfigError::Code::EMPTY_DOMAINS, "no domains configured"},
        {domain::ConfigError::Code::INTERFACE_NOT_FOUND, "interface eth-missing not found"},
        {domain::ConfigError::Code::DRIVER_NOT_FOUND, "driver cloudflare not loaded"},
    };
    EXPECT_EQ(composition::detail::format_config_errors(errors),
              "no domains configured\ninterface eth-missing not found\ndriver cloudflare not loaded");
}

// ===========================================================================
//  make_gateway_options — the driver-gateway bundle
// ===========================================================================

TEST(CompositionAssembly, MakeGatewayOptions_KeepsHttpPolicyAndSetsTheBridgeBudget) {
    http::Options http;
    http.user_agent = "yaddnsc/unit-test";
    http.max_redirects = 3;

    const auto options = composition::detail::make_gateway_options(http);

    EXPECT_EQ(options.http.user_agent, "yaddnsc/unit-test");
    EXPECT_EQ(options.http.max_redirects, 3);
    EXPECT_EQ(options.exchange_budget, std::chrono::seconds(5));
}

// ===========================================================================
//  make_coro_http_options — the coroutine HTTP bundle
// ===========================================================================

TEST(CompositionAssembly, MakeCoroHttpOptions_StampsVersionAndInjectsTheResolver) {
    domain::ResolverSettings resolver;
    resolver.bootstrap_servers = {domain::DnsServer{.address = "192.0.2.53", .port = 53},
                                  domain::DnsServer{.address = "2001:db8::53", .port = 53}};

    const auto options = composition::detail::make_coro_http_options(resolver, nullptr);

    EXPECT_EQ(options.user_agent, std::string{yaddnsc::get_full_version()});
    // A populated resolver callable is what makes hostname targets work at all:
    // /etc/hosts and NSS are never consulted, so an empty one would fail every
    // outbound connect that is not an IP literal.
    EXPECT_TRUE(static_cast<bool>(options.resolve));
    EXPECT_EQ(options.tls_context, nullptr);
}

TEST(CompositionAssembly, MakeCoroHttpOptions_LeavesTheTransportDefaultsAlone) {
    // Assembly supplies the identity, the resolver and the trust context; every
    // other knob keeps the library default instead of being silently tuned.
    const http::Options defaults;

    const auto options = composition::detail::make_coro_http_options(domain::ResolverSettings{}, nullptr);

    EXPECT_EQ(options.version, defaults.version);
    EXPECT_EQ(options.keep_alive, defaults.keep_alive);
    EXPECT_EQ(options.follow_redirects, defaults.follow_redirects);
    EXPECT_EQ(options.max_redirects, defaults.max_redirects);
    EXPECT_EQ(options.connect_timeout, defaults.connect_timeout);
    EXPECT_EQ(options.queue_timeout, defaults.queue_timeout);
    EXPECT_EQ(options.address_family, defaults.address_family);
    EXPECT_EQ(options.factory, defaults.factory);
}

// ===========================================================================
//  fill_bootstrap_servers — configured bootstrap_dns wins
// ===========================================================================

TEST(CompositionAssembly, FillBootstrapServers_ConfiguredBootstrapDnsIsKeptVerbatim) {
    // The short circuit is what keeps a configured bootstrap_dns authoritative:
    // without it the helper would overwrite the user's choice with whatever
    // /etc/resolv.conf happens to list.
    domain::RuntimeConfig config;
    config.resolver.bootstrap_servers = {domain::DnsServer{.address = "192.0.2.53", .port = 5353},
                                         domain::DnsServer{.address = "198.51.100.7", .port = 53}};

    composition::detail::fill_bootstrap_servers(config.resolver);

    ASSERT_EQ(config.resolver.bootstrap_servers.size(), 2u);
    EXPECT_EQ(config.resolver.bootstrap_servers[0].address, "192.0.2.53");
    EXPECT_EQ(config.resolver.bootstrap_servers[0].port, std::uint16_t{5353});
    EXPECT_EQ(config.resolver.bootstrap_servers[1].address, "198.51.100.7");
    EXPECT_EQ(config.resolver.bootstrap_servers[1].port, std::uint16_t{53});
}

TEST(CompositionAssembly, FillBootstrapServers_LeavesTheRestOfTheConfigUntouched) {
    domain::RuntimeConfig config;
    config.resolver.bootstrap_servers = {domain::DnsServer{.address = "192.0.2.53", .port = 53}};
    config.resolver.servers = {domain::DnsServer{.address = "9.9.9.9", .port = 53}};
    config.resolver.strategy = domain::ResolverStrategy::FALLBACK;

    composition::detail::fill_bootstrap_servers(config.resolver);

    ASSERT_EQ(config.resolver.servers.size(), 1u);
    EXPECT_EQ(config.resolver.servers.front().address, "9.9.9.9");
    EXPECT_EQ(config.resolver.strategy, domain::ResolverStrategy::FALLBACK);
    EXPECT_TRUE(config.domains.empty());
}

// ===========================================================================
//  Shared production defaults
// ===========================================================================

TEST(CompositionAssembly, ConfigValidationBudgetIsTheDocumentedFiveSeconds) {
    EXPECT_EQ(composition::detail::CONFIG_VALIDATION_BUDGET, std::chrono::milliseconds(5000));
}

TEST(CompositionAssembly, UpdatePolicyCarriesTheSharedValidationBudget) {
    // `run` and `config test` must apply the same deadline to the same plugin
    // call, so the budget is injected once and never defaulted downstream.
    EXPECT_EQ(composition::detail::UPDATE_POLICY.driver_validation_budget,
              composition::detail::CONFIG_VALIDATION_BUDGET);
}

TEST(CompositionAssembly, DnsPolicyIsTheLibraryDefault) {
    // One policy object goes to both make_coro_http_options and make_dispatcher:
    // the HTTP hostname resolver and the dispatcher must schedule the same way.
    const dns::Policy defaults;
    EXPECT_EQ(composition::detail::DNS_POLICY.attempt_budget, defaults.attempt_budget);
    EXPECT_EQ(composition::detail::DNS_POLICY.connect_budget, defaults.connect_budget);
    EXPECT_EQ(composition::detail::DNS_POLICY.wire_budget, defaults.wire_budget);
    EXPECT_EQ(composition::detail::DNS_POLICY.family_collection_window, defaults.family_collection_window);
    EXPECT_EQ(composition::detail::DNS_POLICY.retry_backoff, defaults.retry_backoff);
    EXPECT_EQ(composition::detail::DNS_POLICY.max_retries, defaults.max_retries);
    EXPECT_EQ(composition::detail::DNS_POLICY.max_recovery_rounds, defaults.max_recovery_rounds);
    EXPECT_EQ(composition::detail::DNS_POLICY.max_concurrent, defaults.max_concurrent);
    EXPECT_EQ(composition::detail::DNS_POLICY.failover_on_negative, defaults.failover_on_negative);
    EXPECT_EQ(composition::detail::DNS_POLICY.failure_cooldown, defaults.failure_cooldown);
}

TEST(CompositionAssembly, SharedNetworkResources_FeedsHttpAndDispatcherIndependently) {
    domain::ResolverSettings resolver;
    resolver.servers = {domain::DnsServer{.address = "1.1.1.1", .port = 53},
                        domain::DnsServer{.address = "tls://dns.example", .port = 853}};
    resolver.bootstrap_servers = {domain::DnsServer{.address = "192.0.2.53", .port = 53}};
    resolver.strategy = domain::ResolverStrategy::FALLBACK;

    const auto resources = composition::detail::make_shared_network_resources(resolver, nullptr);
    const auto http_options = composition::detail::make_coro_http_options(resources);
    const auto dispatcher = composition::detail::make_dispatcher(resolver, resources);

    EXPECT_EQ(http_options.user_agent, resources.user_agent);
    EXPECT_TRUE(static_cast<bool>(http_options.resolve));
    ASSERT_TRUE(dispatcher.has_value());
    ASSERT_NE(*dispatcher, nullptr);
}

// ===========================================================================
//  assemble_verified_runtime — checkpoint & error classification
// ===========================================================================

namespace {

class StubNetworkInterfaces final : public app::NetworkInterfacesPort {
public:
    [[nodiscard]] std::vector<app::InterfaceInfo> list() const override { return {}; }

    [[nodiscard]] std::vector<std::string> names() const override { return {}; }

    [[nodiscard]] std::optional<std::vector<domain::InetAddress>> addresses(std::string_view) const override {
        return std::nullopt;
    }
};

}  // namespace

TEST(CompositionAssembly, AssembleVerifiedRuntime_MissingConfigReturnsConfigOrEnvError) {
    const StubNetworkInterfaces interfaces;
    int checkpoints = 0;
    const auto result = composition::detail::assemble_verified_runtime("/nonexistent/yaddnsc/config.json", interfaces,
                                                                       [&checkpoints] { ++checkpoints; });

    EXPECT_EQ(checkpoints, 1);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, composition::detail::RuntimeAssemblyError::Kind::CONFIG_OR_ENV);
    EXPECT_FALSE(result.error().messages.empty());
}

TEST(CompositionAssembly, AssembleVerifiedRuntime_CheckpointCanInterruptBeforeConfigIo) {
    struct Interrupted {};

    const StubNetworkInterfaces interfaces;
    EXPECT_THROW([[maybe_unused]] const auto result = composition::detail::assemble_verified_runtime(
                     "/nonexistent/yaddnsc/config.json", interfaces, [] { throw Interrupted{}; }),
                 Interrupted);
}