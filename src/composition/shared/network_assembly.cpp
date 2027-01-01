#include "network_assembly.h"

#include <algorithm>
#include <expected>
#include <memory>
#include <utility>
#include <variant>

#include <spdlog/spdlog.h>

#include "composition/shared/policy.h"
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "infrastructure/dns/bootstrap/bootstrap.h"
#include "infrastructure/dns/endpoint/endpoint.h"
#include "infrastructure/dns/resolver/dispatcher.h"
#include "infrastructure/dns/resolver/factory.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/tls/context.h"

#include "config_cmake.h"
#include "version.h"

namespace composition::detail {

std::shared_ptr<const net::TlsContext> make_default_tls_context() {
    auto created = net::TlsContext::create(net::TlsTrustOptions{});
    if (!created) {
        SPDLOG_WARN("No usable TLS trust context could be built; TLS targets will fail to connect");
        return nullptr;
    }
    return std::move(*created);
}

std::shared_ptr<const http::H2Runtime> make_default_h2_runtime() {
    auto runtime = http::H2Runtime::load_default();
    if (runtime) {
        SPDLOG_INFO("HTTP/2 support enabled with libnghttp2 {}", runtime->version());
    }
    return runtime;
}

SharedNetworkResources make_shared_network_resources(const domain::ResolverSettings& resolver,
                                                     std::shared_ptr<const net::TlsContext> tls_context) {
    return SharedNetworkResources{
        .tls_context = std::move(tls_context),
        .h2_runtime = make_default_h2_runtime(),
        .resolve = dns::make_bootstrap_resolver(resolver.bootstrap_servers, DNS_POLICY),
        .user_agent = std::string{yaddnsc::get_full_version()},
    };
}

http::Options make_coro_http_options(const SharedNetworkResources& resources) {
    http::Options opts;
    opts.user_agent = resources.user_agent;
    opts.resolve = resources.resolve;
    opts.tls_context = resources.tls_context;
    opts.h2_runtime = resources.h2_runtime;
    return opts;
}

http::Options make_coro_http_options(const domain::ResolverSettings& resolver,
                                     std::shared_ptr<const net::TlsContext> tls_context) {
    return make_coro_http_options(make_shared_network_resources(resolver, std::move(tls_context)));
}

std::expected<std::unique_ptr<dns::Dispatcher>, domain::ConfigError> make_dispatcher(
    const domain::ResolverSettings& resolver, const SharedNetworkResources& resources) {
    auto endpoints = dns::parse_resolver_endpoints(resolver.servers);
    if (!endpoints) {
        return std::unexpected(
            domain::ConfigError{domain::ConfigError::Code::INVALID_RESOLVER, std::move(endpoints.error())});
    }

    dns::DispatcherDependencies deps;
    deps.tls_context = resources.tls_context;
    deps.h2_runtime = resources.h2_runtime;
    deps.resolve = resources.resolve;
    deps.user_agent = resources.user_agent;
#if YADDNSC_HAS_QUIC
    if (resources.tls_context != nullptr && std::ranges::any_of(*endpoints, [](const dns::ResolverEndpoint& endpoint) {
            return std::holds_alternative<dns::DoqEndpoint>(endpoint);
        })) {
        if (auto quic_ctx = net::QuicContext::create_from(*resources.tls_context)) {
            deps.quic_context = std::move(*quic_ctx);
        } else {
            SPDLOG_WARN("Failed to initialize QUIC trust context; DoQ targets will fail to connect");
        }
    }
#endif
    return dns::make_dispatcher(*endpoints, resolver.strategy, deps, DNS_POLICY).transform_error([](std::string msg) {
        return domain::ConfigError{domain::ConfigError::Code::INVALID_RESOLVER, std::move(msg)};
    });
}

}  // namespace composition::detail
