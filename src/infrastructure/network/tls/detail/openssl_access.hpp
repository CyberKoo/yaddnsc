//
// net — internal immutable OpenSSL access gate for TlsContext.
//
// Never returns a mutable SSL_CTX* or X509_STORE* and never includes QUIC
// headers, preserving TlsContext immutability and strict quic/ -> tls/ layering.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TLS_DETAIL_OPENSSL_ACCESS_HPP
#define YADDNSC_INFRASTRUCTURE_NETWORK_TLS_DETAIL_OPENSSL_ACCESS_HPP

#include <memory>

#include <openssl/ssl.h>
#include <openssl/types.h>
#include <openssl/x509.h>

#include "infrastructure/network/tls/context.h"
#include "infrastructure/network/tls/ssl_handle.h"

namespace net::detail {

struct TlsOpenSslAccess {
    /// Allocate a new client SSL session borrowing @p context's immutable SSL_CTX.
    [[nodiscard]] static SslPtr create_ssl(const TlsContext& context) noexcept {
        return SslPtr{SSL_new(context.context_.get())};
    }

    /// Copy verification mode and ref-counted trust store snapshot from
    /// @p source onto @p target without exposing mutable access to @p source.
    [[nodiscard]] static bool share_trust_to(const TlsContext& source, SSL_CTX* target) noexcept {
        SSL_CTX* const src = source.context_.get();
        if (src == nullptr || target == nullptr) {
            return false;
        }
        const int mode = SSL_CTX_get_verify_mode(src);
        SSL_CTX_set_verify(target, mode, nullptr);
        if ((mode & SSL_VERIFY_PEER) != 0) {
            X509_STORE* store = SSL_CTX_get_cert_store(src);
            if (store == nullptr) {
                return false;
            }
            SSL_CTX_set1_cert_store(target, store);
        }
        return true;
    }

    /// Read-only verification mode query (for white-box trust tests).
    [[nodiscard]] static int verify_mode(const TlsContext& context) noexcept {
        return SSL_CTX_get_verify_mode(context.context_.get());
    }

    /// Verify a certificate against @p context's immutable trust store snapshot.
    [[nodiscard]] static bool verify_cert(const TlsContext& context, X509* cert) noexcept {
        X509_STORE* store = SSL_CTX_get_cert_store(context.context_.get());
        if (store == nullptr || cert == nullptr) {
            return false;
        }
        const std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> verifier{X509_STORE_CTX_new(),
                                                                                       &X509_STORE_CTX_free};
        if (!verifier) {
            return false;
        }
        return X509_STORE_CTX_init(verifier.get(), store, cert, nullptr) == 1 && X509_verify_cert(verifier.get()) == 1;
    }
};

}  // namespace net::detail

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TLS_DETAIL_OPENSSL_ACCESS_HPP
