#include "network_assembly.h"

#include <algorithm>
#include <expected>
#include <memory>
#include <utility>

#include <spdlog/spdlog.h>

#include "composition/shared/policy.h"
#include "domain/config/dns_config.h"
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "infrastructure/dns/bootstrap/bootstrap.h"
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

http::Options make_coro_http_options(const domain::ResolverSettings& resolver,
                                     std::shared_ptr<const net::TlsContext> tls_context) {
    http::Options opts;
    opts.user_agent = yaddnsc::get_full_version();
    opts.resolve = dns::make_bootstrap_resolver(resolver.bootstrap_servers, DNS_POLICY);
    opts.tls_context = std::move(tls_context);
    return opts;
}

std::expected<std::unique_ptr<dns::Dispatcher>, domain::ConfigError> make_dispatcher(
    const domain::ResolverSettings& resolver, const http::Options& http_options) {
    dns::DispatcherDependencies deps;
    deps.tls_context = http_options.tls_context;
    deps.resolve = http_options.resolve;
    deps.user_agent = http_options.user_agent;
#if YADDNSC_HAS_DOQ
    if (http_options.tls_context != nullptr &&
        std::ranges::any_of(resolver.servers,
                            [](const domain::DnsServer& server) { return server.address.starts_with("quic://"); })) {
        if (auto quic_ctx = net::QuicContext::create_from(*http_options.tls_context)) {
            deps.quic_context = std::move(*quic_ctx);
        } else {
            SPDLOG_WARN("Failed to initialize QUIC trust context; DoQ targets will fail to connect");
        }
    }
#endif
    auto dispatcher = dns::make_dispatcher(resolver, deps, DNS_POLICY);
    if (!dispatcher) {
        return std::unexpected(
            domain::ConfigError{domain::ConfigError::Code::INVALID_RESOLVER, std::move(dispatcher.error())});
    }
    return std::move(*dispatcher);
}

}  // namespace composition::detail
