#include "context.h"

#include <expected>
#include <memory>
#include <utility>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/tls/context.h"
#include "infrastructure/network/tls/detail/openssl_access.hpp"
#include "infrastructure/network/tls/openssl_error.hpp"

namespace net {

QuicContext::QuicContext(ConstructionKey, detail::SslCtxPtr context) : context_(std::move(context)) {}

std::expected<std::shared_ptr<const QuicContext>, IoError> QuicContext::create_from(const TlsContext& tls_context) {
    detail::SslCtxPtr context{SSL_CTX_new(OSSL_QUIC_client_method())};
    if (!context) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_CTX_new(OSSL_QUIC_client_method) failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::CONNECTION_FAILED);
    }

    if (!detail::TlsOpenSslAccess::share_trust_to(tls_context, context.get())) {
        SPDLOG_DEBUG("TLS context has no X509_STORE to share with QUIC context");
        return std::unexpected(IoError::CONNECTION_FAILED);
    }

    // Enable partial writes so non-blocking SSL_write_ex/SSL_write_ex2 calls
    // return short progress or WANT_WRITE with zero bytes buffered, avoiding
    // stale OpenSSL all-or-nothing retry state if a blocked write is cancelled.
    SSL_CTX_set_mode(context.get(), SSL_MODE_ENABLE_PARTIAL_WRITE);

    return std::make_shared<QuicContext>(ConstructionKey{}, std::move(context));
}

}  // namespace net
