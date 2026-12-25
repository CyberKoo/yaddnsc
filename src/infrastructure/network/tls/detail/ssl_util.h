//
// net — internal TLS/QUIC OpenSSL error classification and peer label helpers.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TLS_DETAIL_SSL_UTIL_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TLS_DETAIL_SSL_UTIL_H

#include <cstdint>
#include <string>

#include "domain/network/inet_address.h"
#include "infrastructure/network/transport/options.h"

namespace net::detail {

enum class SslWaitAction { WAIT_READ, WAIT_WRITE, END_OF_STREAM, FAILED };

/// Classify SSL_get_error() into a coroutine wait/terminal action.
[[nodiscard]] SslWaitAction classify_ssl_error(int ssl_error) noexcept;

/// Format "sni-name-or-ip:port" for TLS/QUIC diagnostics.
[[nodiscard]] std::string format_peer_label(const TlsOptions& tls_options, const domain::InetAddress& address,
                                            std::uint16_t port);

}  // namespace net::detail

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TLS_DETAIL_SSL_UTIL_H
