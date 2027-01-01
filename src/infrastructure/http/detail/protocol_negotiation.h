//
// http/detail — ALPN policy and post-connect HTTP/1.x vs HTTP/2 selection.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_PROTOCOL_NEGOTIATION_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_PROTOCOL_NEGOTIATION_H

#include <chrono>
#include <expected>
#include <memory>
#include <string_view>

#include "infrastructure/http/error.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/transport/options.h"

namespace net {
class Stream;
}  // namespace net

namespace http::detail {

class PooledConnection;

/// Compute effective TLS options (SNI + ALPN) for dialing `scheme://host`.
/// Rejects explicit HttpVersion::V2 when `scheme != "https"` or no H2Runtime
/// is loaded. Leaves explicit caller-supplied `options.tls.alpn_proto` intact.
[[nodiscard]] std::expected<net::TlsOptions, Error> effective_tls_options(std::string_view scheme,
                                                                          std::string_view host,
                                                                          const Options& options);

/// Wrap a newly connected stream as H2Connection or H1Connection according to
/// negotiated ALPN and `options.version`.
[[nodiscard]] std::expected<std::shared_ptr<PooledConnection>, Error> make_negotiated_connection(
    std::unique_ptr<net::Stream> stream, const Origin& origin, const Options& options,
    std::chrono::seconds idle_timeout = std::chrono::seconds{0});

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_PROTOCOL_NEGOTIATION_H
