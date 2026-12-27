//
// net — opaque OpenSSL handle RAII wrappers.
//
// Keeps <openssl/types.h> and domain/option headers out of public headers so
// downstream targets stay free of transitive OpenSSL and option dependencies.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TLS_SSL_HANDLE_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TLS_SSL_HANDLE_H

#include <memory>

struct ssl_st;
struct ssl_ctx_st;

namespace net::detail {

/// Frees an OpenSSL SSL session.
struct SslDeleter {
    static void operator()(ssl_st* ssl) noexcept;
};

using SslPtr = std::unique_ptr<ssl_st, SslDeleter>;

/// Frees an OpenSSL SSL_CTX.
struct SslCtxDeleter {
    static void operator()(ssl_ctx_st* ctx) noexcept;
};

using SslCtxPtr = std::unique_ptr<ssl_ctx_st, SslCtxDeleter>;

}  // namespace net::detail

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TLS_SSL_HANDLE_H
