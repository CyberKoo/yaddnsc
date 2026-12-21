//
// net — the QUIC connection abstraction for request/response bidirectional streams.
//
// OpenSslQuicConnection implements it, and the DoQ resolver drives its protocol
// code through this interface so tests can inject an in-memory fake without
// sockets or OpenSSL headers.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_CONNECTION_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_CONNECTION_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <vector>

#include "coro/task.hpp"
#include "domain/network/inet_address.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"

namespace net {

class QuicContext;

/// A persistent QUIC client connection capable of opening bidirectional streams.
///
/// Ownership: an implementation owns its UDP socket and QUIC session; `close()`
/// releases both. Non-movable so `this` stays valid for the lifetime of any Task
/// returned by the connection.
/// Failure: expected<T, IoError> reports CONNECTION_FAILED, TLS_HANDSHAKE_FAILED,
/// or RESPONSE_TOO_LARGE. Cancellation throws `coro::Cancelled`; deadlines are
/// carried by the caller's cancel scope.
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
    [[nodiscard]] virtual coro::Task<std::expected<void, IoError>> ensure_connected() = 0;

    /// Open a new bidirectional stream, send @p request, conclude the write half
    /// (FIN), and read the peer's response up to @p max_response_bytes until EOF.
    [[nodiscard]] virtual coro::Task<std::expected<std::vector<std::uint8_t>, IoError>> exchange_stream(
        std::span<const std::uint8_t> request, std::size_t max_response_bytes) = 0;

    /// Release the session and socket. Idempotent; never throws.
    virtual void close() noexcept = 0;

    /// True while the QUIC session is believed usable.
    [[nodiscard]] virtual bool connected() const noexcept = 0;
};

/// Factory for QUIC client connections. Tests may inject a fake implementation.
/// Thread safety: loop thread only.
class QuicConnectionFactory {
public:
    QuicConnectionFactory() = default;
    QuicConnectionFactory(const QuicConnectionFactory&) = delete;
    QuicConnectionFactory& operator=(const QuicConnectionFactory&) = delete;
    virtual ~QuicConnectionFactory() = default;

    /// Build a QUIC connection to @p address:@p port. A null trust context fails
    /// closed at connect time.
    [[nodiscard]] virtual std::unique_ptr<QuicConnection> create_quic(
        domain::InetAddress address, std::uint16_t port, const ConnectOptions& options, const TlsOptions& tls_options,
        std::shared_ptr<const QuicContext> quic_context) = 0;
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_CONNECTION_H
