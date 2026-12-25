//
// net — TlsContext: the immutable, pre-built OpenSSL client trust context.
//
// Building a trust context reads the filesystem (CA discovery and load), so it
// is a blocking operation and must run off the event loop: before the loop
// starts, or from coro::offload. A stream receives an already-built context and
// never loads a CA bundle during a handshake.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TLS_CONTEXT_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TLS_CONTEXT_H

#include <expected>
#include <memory>

#include "infrastructure/network/tls/ssl_handle.h"
#include "infrastructure/network/transport/io_error.h"

namespace net {
struct TlsTrustOptions;

namespace detail {
struct TlsOpenSslAccess;
}  // namespace detail

/// An immutable OpenSSL client SSL_CTX plus the verification policy it was
/// built from.
///
/// Ownership: produced by create() and shared as std::shared_ptr<const
/// TlsContext>; SSL sessions borrow the handle, so the context must outlive every
/// stream built from it. Immutable once built, and OpenSSL allows independent SSL
/// sessions to share one SSL_CTX concurrently.
/// Failure: create() returns expected<..., IoError> with CONNECTION_FAILED for a
/// failed SSL_CTX build or a missing/unloadable trust store. It never falls back
/// to OpenSSL's lazy default-verify paths.
class TlsContext {
private:
    struct ConstructionKey {
        explicit ConstructionKey() = default;
    };

public:
    /// Passkey-protected constructor for std::make_shared inside create().
    TlsContext(ConstructionKey, detail::SslCtxPtr context);

    /// Build a context from @p options. Performs certificate file I/O (CA
    /// discovery and load), so it must be called off the event loop — before the
    /// loop starts or from coro::offload — never from a coroutine running on the
    /// loop thread.
    [[nodiscard]] static std::expected<std::shared_ptr<const TlsContext>, IoError> create(
        const TlsTrustOptions& options);

    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;

private:
    friend struct detail::TlsOpenSslAccess;

    detail::SslCtxPtr context_;
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TLS_CONTEXT_H
