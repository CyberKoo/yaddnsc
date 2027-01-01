#ifndef YADDNSC_COMPOSITION_SHARED_NETWORK_ASSEMBLY_H
#define YADDNSC_COMPOSITION_SHARED_NETWORK_ASSEMBLY_H

#include <expected>
#include <memory>
#include <string>

#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "infrastructure/http/h2_runtime.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/address/host_resolver.h"
#include "infrastructure/network/tls/context.h"

namespace dns {
class Dispatcher;
}  // namespace dns

namespace composition::detail {

/// Shared outbound transport dependencies assembled once in composition and
/// injected independently into HTTP clients and DNS resolvers.
struct SharedNetworkResources {
    std::shared_ptr<const net::TlsContext> tls_context{};
    std::shared_ptr<const http::H2Runtime> h2_runtime{};
    net::HostResolver resolve{};
    std::string user_agent{};
};

/// Build the shared default TLS trust context off the loop (CA bundle discovery
/// and load perform blocking file I/O). Returns nullptr when no usable trust
/// store exists so TLS connections fail closed at connect time.
[[nodiscard]] std::shared_ptr<const net::TlsContext> make_default_tls_context();

/// Load the optional runtime libnghttp2 handle once off the loop. Returns
/// nullptr when unavailable or incompatible so HTTPS falls back to HTTP/1.1.
[[nodiscard]] std::shared_ptr<const http::H2Runtime> make_default_h2_runtime();

/// Assemble shared network resources (user agent, bootstrap resolver, and TLS
/// trust context) once per command invocation.
[[nodiscard]] SharedNetworkResources make_shared_network_resources(const domain::ResolverSettings& resolver,
                                                                   std::shared_ptr<const net::TlsContext> tls_context);

/// Coroutine HTTP policy derived from shared network resources.
[[nodiscard]] http::Options make_coro_http_options(const SharedNetworkResources& resources);

/// Convenience overload for callers that only need coroutine HTTP options.
[[nodiscard]] http::Options make_coro_http_options(const domain::ResolverSettings& resolver,
                                                   std::shared_ptr<const net::TlsContext> tls_context);

/// The single dispatcher recipe: parse endpoints once, assemble DNS_POLICY,
/// shared trust context (and QUIC context when DoQ endpoints are present), and
/// return factory rejections as a ConfigError.
[[nodiscard]] std::expected<std::unique_ptr<dns::Dispatcher>, domain::ConfigError> make_dispatcher(
    const domain::ResolverSettings& resolver, const SharedNetworkResources& resources);

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_NETWORK_ASSEMBLY_H
