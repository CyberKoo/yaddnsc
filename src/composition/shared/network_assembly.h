#ifndef YADDNSC_COMPOSITION_SHARED_NETWORK_ASSEMBLY_H
#define YADDNSC_COMPOSITION_SHARED_NETWORK_ASSEMBLY_H

#include <expected>
#include <memory>

#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/tls/context.h"

namespace dns {
class Dispatcher;
}  // namespace dns

namespace composition::detail {

/// Build the shared default TLS trust context off the loop (CA bundle discovery
/// and load perform blocking file I/O). Returns nullptr when no usable trust
/// store exists so TLS connections fail closed at connect time.
[[nodiscard]] std::shared_ptr<const net::TlsContext> make_default_tls_context();

/// Shared coroutine HTTP policy (user agent, bootstrap DNS resolver, and TLS
/// trust context) for the commands that perform coroutine HTTP requests.
[[nodiscard]] http::Options make_coro_http_options(const domain::ResolverSettings& resolver,
                                                   std::shared_ptr<const net::TlsContext> tls_context);

/// The single dispatcher recipe: DNS_POLICY, the shared trust context (and QUIC
/// context when DoQ targets are configured), with factory rejections returned as
/// a ConfigError.
[[nodiscard]] std::expected<std::unique_ptr<dns::Dispatcher>, domain::ConfigError> make_dispatcher(
    const domain::ResolverSettings& resolver, const http::Options& http_options);

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_NETWORK_ASSEMBLY_H
