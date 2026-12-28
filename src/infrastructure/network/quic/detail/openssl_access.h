//
// net — internal OpenSSL access gate for QuicContext.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_OPENSSL_ACCESS_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_OPENSSL_ACCESS_H

#include <openssl/ssl.h>
#include <openssl/types.h>

#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/tls/ssl_handle.h"

#include "config_cmake.h"

namespace net::detail {

#if YADDNSC_HAS_QUIC

struct QuicOpenSslAccess {
    [[nodiscard]] static SslPtr create_ssl(const QuicContext& context) noexcept {
        return SslPtr{SSL_new(context.context_.get())};
    }
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace net::detail

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_OPENSSL_ACCESS_H
