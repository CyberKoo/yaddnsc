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

#include <openssl/types.h>

#include "infrastructure/network/transport/io_error.h"

#include "config_cmake.h"

namespace net {

class TlsContext;

#if YADDNSC_HAS_DOQ

/// Immutable OpenSSL QUIC client context derived from a pre-built TlsContext.
///
/// Ownership: produced by create_from() and shared as std::shared_ptr<const
/// QuicContext>; individual QUIC SSL objects created by create_ssl() borrow the
/// underlying SSL_CTX, so this context must outlive every connection using it.
/// Failure: create_from() returns expected<..., IoError> with CONNECTION_FAILED
/// if the OpenSSL QUIC context cannot be initialized.
/// Thread safety: immutable after construction; safe for concurrent create_ssl().
class QuicContext {
public:
    /// Build a QUIC client context sharing @p tls_context's verification mode
    /// and pre-loaded X509_STORE snapshot. Performs no filesystem I/O.
    [[nodiscard]] static std::expected<std::shared_ptr<const QuicContext>, IoError> create_from(
        const TlsContext& tls_context);

    /// Allocate a new OpenSSL QUIC SSL handle from this context; caller takes
    /// ownership and must free with SSL_free(). Returns nullptr on allocation
    /// failure.
    [[nodiscard]] SSL* create_ssl() const noexcept;

    QuicContext(const QuicContext&) = delete;
    QuicContext& operator=(const QuicContext&) = delete;

private:
    struct ConstructionKey {
        explicit ConstructionKey() = default;
    };

    QuicContext(ConstructionKey, std::shared_ptr<SSL_CTX> context);

    std::shared_ptr<SSL_CTX> context_;
};

#endif  // YADDNSC_HAS_DOQ

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONTEXT_H
