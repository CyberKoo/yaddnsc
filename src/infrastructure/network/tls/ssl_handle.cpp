//
// net — OpenSSL handle deleters and shared TLS/QUIC helpers implementation.
//

#include "ssl_handle.h"

#include <openssl/ssl.h>

#include "infrastructure/network/tls/detail/ssl_util.h"

namespace net::detail {

void SslDeleter::operator()(ssl_st* ssl) const noexcept {
    SSL_free(ssl);
}

void SslCtxDeleter::operator()(ssl_ctx_st* ctx) const noexcept {
    SSL_CTX_free(ctx);
}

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
        return *tls_options.sni_hostname + ':' + std::to_string(port);
    }
    return address.to_string() + ':' + std::to_string(port);
}

}  // namespace net::detail
