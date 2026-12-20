#include "context.h"

#include <expected>
#include <memory>
#include <utility>

#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include "infrastructure/network/tls/context.h"
#include "infrastructure/network/tls/openssl_error.hpp"

namespace net {

QuicContext::QuicContext(ConstructionKey, std::shared_ptr<SSL_CTX> context) : context_(std::move(context)) {}

std::expected<std::shared_ptr<const QuicContext>, IoError> QuicContext::create_from(const TlsContext& tls_context) {
    std::shared_ptr<SSL_CTX> context{SSL_CTX_new(OSSL_QUIC_client_method()), &SSL_CTX_free};
    if (!context) {
        SPDLOG_ERROR("SSL_CTX_new(OSSL_QUIC_client_method) failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::CONNECTION_FAILED);
    }

    const int verify_mode = SSL_CTX_get_verify_mode(tls_context.native_handle());
    SSL_CTX_set_verify(context.get(), verify_mode, nullptr);
    if ((verify_mode & SSL_VERIFY_PEER) != 0) {
        X509_STORE* store = SSL_CTX_get_cert_store(tls_context.native_handle());
        if (store == nullptr) {
            SPDLOG_ERROR("TLS context has no X509_STORE to share with QUIC context");
            return std::unexpected(IoError::CONNECTION_FAILED);
        }
        SSL_CTX_set1_cert_store(context.get(), store);
    }

    return std::shared_ptr<const QuicContext>(new QuicContext(ConstructionKey{}, std::move(context)));
}

SSL* QuicContext::create_ssl() const noexcept {
    return SSL_new(context_.get());
}

}  // namespace net
