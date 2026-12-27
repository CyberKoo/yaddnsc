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
#include <optional>
#include <span>
#include <vector>

#include "coro/task.hpp"
#include "domain/network/inet_address.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"

namespace net {

class QuicContext;

/// Outbound QUIC application error codes supplied by the application protocol
/// layer (e.g. RFC 9250 §4.3 DoQ codes injected by DoqResolver).
struct QuicAppErrorCodes {
    /// Application error code sent on graceful CONNECTION_CLOSE.
    std::uint64_t graceful_close{0};
    /// Application error code sent on send-side RESET_STREAM before FIN.
    /// Note: OpenSSL 3.2–3.5 exposes no public API to set a non-zero error code
    /// on outbound STOP_SENDING frames after send-side FIN; freeing the stream
    /// sends STOP_SENDING(0).
    std::uint64_t stream_cancel{0};
};

/// Failure category for a QUIC bidirectional stream exchange.
///
/// `CONNECTION_FAILED` invalidates the shared QUIC session. All other codes are
/// stream-scoped: only the failing stream is affected and the shared connection
/// stays usable for concurrent and subsequent streams.
enum class QuicStreamErrorCode {
    CONNECTION_FAILED,   ///< The QUIC connection itself failed or closed.
    RESPONSE_TOO_LARGE,  ///< Peer response exceeded the caller's byte limit; only this stream was reset.
    STREAM_RESET,        ///< Peer reset or aborted only this stream (RESET_STREAM / STOP_SENDING).
    STREAM_LIMIT,        ///< Peer stream-concurrency limit prevented opening a new stream right now.
};

/// Structured failure reported by QuicConnection::exchange_stream().
///
/// Invariant: `app_error_code()` may be present only on `CONNECTION_FAILED`
/// (peer application-level CONNECTION_CLOSE) and `STREAM_RESET` (peer
/// RESET_STREAM / STOP_SENDING). `RESPONSE_TOO_LARGE` and `STREAM_LIMIT` never
/// carry an application error code.
class QuicStreamError {
public:
    [[nodiscard]] static constexpr QuicStreamError connection_failed(
        const std::optional<std::uint64_t> app_error_code = std::nullopt) noexcept {
        return QuicStreamError{QuicStreamErrorCode::CONNECTION_FAILED, app_error_code};
    }

    [[nodiscard]] static constexpr QuicStreamError stream_reset(
        const std::optional<std::uint64_t> app_error_code = std::nullopt) noexcept {
        return QuicStreamError{QuicStreamErrorCode::STREAM_RESET, app_error_code};
    }

    [[nodiscard]] static constexpr QuicStreamError response_too_large() noexcept {
        return QuicStreamError{QuicStreamErrorCode::RESPONSE_TOO_LARGE, std::nullopt};
    }

    [[nodiscard]] static constexpr QuicStreamError stream_limit() noexcept {
        return QuicStreamError{QuicStreamErrorCode::STREAM_LIMIT, std::nullopt};
    }

    [[nodiscard]] constexpr QuicStreamErrorCode code() const noexcept { return code_; }

    [[nodiscard]] constexpr std::optional<std::uint64_t> app_error_code() const noexcept { return app_error_code_; }

    [[nodiscard]] bool operator==(const QuicStreamError&) const noexcept = default;

private:
    constexpr QuicStreamError(const QuicStreamErrorCode code,
                              const std::optional<std::uint64_t> app_error_code) noexcept
        : code_(code), app_error_code_(app_error_code) {}

    QuicStreamErrorCode code_;
    std::optional<std::uint64_t> app_error_code_;
};

/// A persistent QUIC client connection capable of opening bidirectional streams.
///
/// Ownership: an implementation owns its UDP socket and QUIC session; `close()`
/// releases both. Non-movable so `this` stays valid for the lifetime of any Task
/// returned by the connection.
/// Failure: `ensure_connected()` reports IoError::CONNECTION_FAILED or
/// IoError::TLS_HANDSHAKE_FAILED; `exchange_stream()` reports QuicStreamError,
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
    [[nodiscard]] virtual coro::Task<std::expected<void, IoError>> ensure_connected() = 0;

    /// Open a new bidirectional stream, send @p request, conclude the write half
    /// (FIN), and read the peer's response up to @p max_response_bytes until EOF.
    [[nodiscard]] virtual coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> exchange_stream(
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
    QuicConnectionFactory(QuicConnectionFactory&&) = delete;
    QuicConnectionFactory& operator=(QuicConnectionFactory&&) = delete;
    virtual ~QuicConnectionFactory() = default;

    /// Build a QUIC connection to @p address:@p port. A null trust context fails
    /// closed at connect time.
    [[nodiscard]] virtual std::unique_ptr<QuicConnection> create_quic(domain::InetAddress address, std::uint16_t port,
                                                                      const ConnectOptions& options,
                                                                      const TlsOptions& tls_options,
                                                                      std::shared_ptr<const QuicContext> quic_context,
                                                                      QuicAppErrorCodes app_errors = {}) = 0;
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_CONNECTION_H
