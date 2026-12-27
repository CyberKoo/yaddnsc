//
// net — internal TLS/QUIC OpenSSL error classification and peer label helpers.
//

#include "ssl_util.h"

#include <cstdint>
#include <string>

#include <openssl/ssl.h>

#include "domain/network/inet_address.h"
#include "infrastructure/network/transport/options.h"
#include "support/fmt.hpp"

namespace net::detail {

SslWaitAction classify_ssl_error(const int ssl_error) noexcept {
    switch (ssl_error) {
        case SSL_ERROR_WANT_READ:
            return SslWaitAction::WAIT_READ;
        case SSL_ERROR_WANT_WRITE:
            return SslWaitAction::WAIT_WRITE;
        case SSL_ERROR_ZERO_RETURN:
            return SslWaitAction::END_OF_STREAM;
        default:
            return SslWaitAction::FAILED;
    }
}

std::string format_peer_label(const TlsOptions& tls_options, const domain::InetAddress& address,
                              const std::uint16_t port) {
    if (tls_options.sni_hostname.has_value()) {
        return fmt::format("{}:{}", *tls_options.sni_hostname, port);
    }
    return fmt::format("{}:{}", address.to_string(), port);
}

}  // namespace net::detail
