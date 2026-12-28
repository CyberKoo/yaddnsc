//
// net — generic QUIC connection abstraction supporting multiplexed bidirectional
// and unidirectional streams, active open, and remote stream accept.
//
// OpenSslQuicConnection implements it, and protocol layers (such as DoQ) drive
// their wire logic through this interface so tests can inject in-memory fakes
// without sockets or OpenSSL headers.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_CONNECTION_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_CONNECTION_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "coro/task.hpp"
#include "domain/network/inet_address.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_options.h"
#include "infrastructure/network/transport/quic_stream.h"

namespace net {

class QuicContext;

/// A persistent QUIC client connection supporting multiplexed streams.
///
/// Ownership & lifetime: an implementation owns its UDP socket and QUIC
/// session; `close()` terminates the current session and wakes/aborts any
/// in-flight `ensure_connected()`, `open_stream()`, `accept_stream()`, and
/// stream operations (deferring teardown until active operations unwind). A
/// subsequent `ensure_connected()` called after `close()` (once active
/// operations and any stale failed streams have drained) establishes a new
/// session. The connection MUST outlive every QuicStream created from it and
/// every pending connection or stream operation; destroying a connection with
/// live streams or pending operations terminates in production (with an
/// assertion for Debug diagnosis). Non-movable so `this` stays valid for the
/// lifetime of any Task returned by the connection.
/// Failure: `ensure_connected()` reports IoError::CONNECTION_FAILED or
/// IoError::TLS_HANDSHAKE_FAILED; stream operations report QuicStreamError,
/// distinguishing connection-level failures from stream-isolated failures and
/// forwarding peer QUIC application error codes when available. Cancellation
/// throws `coro::Cancelled`; deadlines are carried by the caller's cancel scope.
/// Thread safety: loop thread only; multiple streams may run concurrently on a
/// single connection.
class QuicConnection {
public:
    QuicConnection() = default;
    QuicConnection(const QuicConnection&) = delete;
    QuicConnection& operator=(const QuicConnection&) = delete;
    QuicConnection(QuicConnection&&) = delete;
    QuicConnection& operator=(QuicConnection&&) = delete;
    virtual ~QuicConnection() = default;

    /// Connect (or reconnect) the QUIC session. Idempotent while healthy.
    /// Fails with `IoError::CONNECTION_FAILED` if `close()` is called while
    /// this call is queued or handshaking.
    [[nodiscard]] virtual coro::Task<std::expected<void, IoError>> ensure_connected() = 0;

    /// Open a new locally initiated bidirectional or unidirectional stream.
    /// Waits for peer MAX_STREAMS credit when stream-count limited, bounded by
    /// the caller's cancel scope.
    [[nodiscard]] virtual coro::Task<std::expected<std::unique_ptr<QuicStream>, QuicStreamError>> open_stream(
        QuicStreamType type) = 0;

    /// Accept the next peer-initiated stream. Returns
    /// `INCOMING_STREAMS_DISABLED` when the connection policy rejects incoming
    /// streams.
    [[nodiscard]] virtual coro::Task<std::expected<std::unique_ptr<QuicStream>, QuicStreamError>> accept_stream() = 0;

    /// Terminate the current session, wake in-flight operations, and release
    /// resources once active operations unwind. Idempotent; never throws.
    virtual void close() noexcept = 0;

    /// True while the QUIC session is established and usable.
    [[nodiscard]] virtual bool connected() const noexcept = 0;

    /// Negotiated ALPN protocol token while connected, or empty otherwise.
    [[nodiscard]] virtual std::string_view selected_alpn() const noexcept = 0;

    /// Convenience request/response exchange built on `open_stream(BIDI)`:
    /// send @p request, conclude the write half (FIN), and read up to
    /// @p max_response_bytes until peer EOF.
    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> exchange_stream(
        std::span<const std::uint8_t> request, std::size_t max_response_bytes);
};

/// Factory for QUIC client connections. Tests may inject a fake implementation.
/// Thread safety: loop thread only.
class QuicConnectionFactory {
public:
    QuicConnectionFactory() = default;
    QuicConnectionFactory(const QuicConnectionFactory&) = delete;
    QuicConnectionFactory& operator=(const QuicConnectionFactory&) = delete;
    QuicConnectionFactory(QuicConnectionFactory&&) = delete;
    QuicConnectionFactory& operator=(QuicConnectionFactory&&) = delete;
    virtual ~QuicConnectionFactory() = default;

    /// Build a QUIC connection to @p address:@p port. A null trust context fails
    /// closed at connect time.
    [[nodiscard]] virtual std::unique_ptr<QuicConnection> create_quic(domain::InetAddress address, std::uint16_t port,
                                                                      const ConnectOptions& options,
                                                                      const TlsOptions& tls_options,
                                                                      std::shared_ptr<const QuicContext> quic_context,
                                                                      const QuicOptions& quic_options = {}) = 0;
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_CONNECTION_H
