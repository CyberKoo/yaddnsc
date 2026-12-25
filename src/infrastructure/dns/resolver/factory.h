//
// dns — build a coroutine dispatcher from resolver settings.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_FACTORY_H
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_FACTORY_H

#include <expected>
#include <memory>
#include <string>
#include <vector>

#include "infrastructure/dns/endpoint/policy.h"  // IWYU pragma: keep — Policy default argument requires the complete type
#include "infrastructure/dns/resolver/dispatcher.h"

namespace domain {
struct DnsServer;
struct ResolverSettings;
}  // namespace domain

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
    std::string user_agent{};
};

/// Build a Dispatcher from normalized resolver settings using injected
/// composition dependencies (shared TLS/QUIC contexts and User-Agent policy).
/// Returns an error diagnostic message on invalid server definitions or
/// unsupported transports instead of throwing std::invalid_argument.
[[nodiscard]] std::expected<std::unique_ptr<Dispatcher>, std::string> make_dispatcher(
    const domain::ResolverSettings& settings, const std::vector<domain::DnsServer>& bootstrap,
    const DispatcherDependencies& deps, Policy policy = {});

/// Convenience overload preserving existing callers that supply only TlsContext.
[[nodiscard]] std::expected<std::unique_ptr<Dispatcher>, std::string> make_dispatcher(
    const domain::ResolverSettings& settings, const std::vector<domain::DnsServer>& bootstrap,
    const std::shared_ptr<const net::TlsContext>& tls_context, Policy policy = {});

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_FACTORY_H
