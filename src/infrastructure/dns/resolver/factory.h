//
// dns — build a coroutine dispatcher from resolver endpoints or settings.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_FACTORY_H
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_FACTORY_H

#include <expected>
#include <memory>
#include <span>
#include <string>

#include "domain/config/dns_config.h"
#include "infrastructure/dns/endpoint/endpoint.h"
#include "infrastructure/dns/endpoint/policy.h"  // IWYU pragma: keep — Policy default argument requires the complete type
#include "infrastructure/dns/resolver/dispatcher.h"
#include "infrastructure/network/address/host_resolver.h"

namespace domain {
struct ResolverSettings;
}  // namespace domain

namespace http {
class H2Runtime;
}  // namespace http

namespace net {
class QuicContext;
class TlsContext;
}  // namespace net

namespace dns {

/// Composition-injected transport dependencies shared across all backends built
/// for one Dispatcher.
struct DispatcherDependencies {
    std::shared_ptr<const net::TlsContext> tls_context{};
    std::shared_ptr<const net::QuicContext> quic_context{};
    std::shared_ptr<const http::H2Runtime> h2_runtime{};
    /// Shared bootstrap hostname resolver. When empty in the settings overload,
    /// `make_dispatcher` builds one from `settings.bootstrap_servers`.
    net::HostResolver resolve{};
    std::string user_agent{};
};

/// Build a Dispatcher directly from already-parsed, strongly-typed endpoints
/// (avoiding duplicate endpoint parsing in composition).
[[nodiscard]] std::expected<std::unique_ptr<Dispatcher>, std::string> make_dispatcher(
    std::span<const ResolverEndpoint> endpoints, domain::ResolverStrategy strategy, const DispatcherDependencies& deps,
    Policy policy = {});

/// Build a Dispatcher from normalized resolver settings using injected
/// composition dependencies (shared TLS/QUIC contexts, bootstrap resolver, and
/// User-Agent policy). Returns an error diagnostic message on invalid server
/// definitions or unsupported transports instead of throwing std::invalid_argument.
[[nodiscard]] std::expected<std::unique_ptr<Dispatcher>, std::string> make_dispatcher(
    const domain::ResolverSettings& settings, const DispatcherDependencies& deps, Policy policy = {});

/// Convenience overload preserving callers that supply only TlsContext.
[[nodiscard]] std::expected<std::unique_ptr<Dispatcher>, std::string> make_dispatcher(
    const domain::ResolverSettings& settings, std::shared_ptr<const net::TlsContext> tls_context, Policy policy = {});

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_FACTORY_H
