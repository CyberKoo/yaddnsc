//
// net — OpenSSL handle deleters implementation.
//

#include "ssl_handle.h"

#include <openssl/ssl.h>

namespace net::detail {

void SslDeleter::operator()(ssl_st* ssl) noexcept {
    SSL_free(ssl);
}

void SslCtxDeleter::operator()(ssl_ctx_st* ctx) noexcept {
    SSL_CTX_free(ctx);
}

}  // namespace net::detail
