//
// net — QuicContext: immutable OpenSSL QUIC client trust context.
//
// Built from an already-loaded TlsContext so it shares the same fail-closed
// X509_STORE snapshot without performing additional filesystem I/O and without
// coupling QUIC initialization failures into TLS-only callers.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONTEXT_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONTEXT_H

#include <expected>
#include <memory>

#include "infrastructure/network/tls/ssl_handle.h"
#include "infrastructure/network/transport/io_error.h"

#include "config_cmake.h"

namespace net {

class TlsContext;

namespace detail {
struct QuicOpenSslAccess;
}  // namespace detail

#if YADDNSC_HAS_QUIC

/// Immutable OpenSSL QUIC client context derived from a pre-built TlsContext.
///
/// Ownership: produced by create_from() and shared as std::shared_ptr<const
/// QuicContext>; individual QUIC SSL objects borrow the underlying SSL_CTX, so
/// this context must outlive every connection using it.
/// Failure: create_from() returns expected<..., IoError> with CONNECTION_FAILED
/// if the OpenSSL QUIC context cannot be initialized.
/// Thread safety: immutable after construction; safe for concurrent use.
class QuicContext {
private:
    struct ConstructionKey {
        explicit ConstructionKey() = default;
    };

public:
    /// Passkey-protected constructor for std::make_shared inside create_from().
    QuicContext(ConstructionKey, detail::SslCtxPtr context);

    /// Build a QUIC client context sharing @p tls_context's verification mode
    /// and pre-loaded X509_STORE snapshot. Performs no filesystem I/O.
    [[nodiscard]] static std::expected<std::shared_ptr<const QuicContext>, IoError> create_from(
        const TlsContext& tls_context);

    QuicContext(const QuicContext&) = delete;
    QuicContext& operator=(const QuicContext&) = delete;

private:
    friend struct detail::QuicOpenSslAccess;

    detail::SslCtxPtr context_;
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONTEXT_H
