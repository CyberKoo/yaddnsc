//
// net — generic QUIC stream abstraction and error vocabulary.
//
// OpenSslQuicStream implements this interface, and higher-level protocol
// layers (such as DoQ via exchange_stream) consume it without depending on
// OpenSSL headers.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_STREAM_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_STREAM_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "coro/task.hpp"

namespace net {

/// Maximum valid RFC 9000 QUIC application error code (62-bit unsigned varint).
inline constexpr std::uint64_t MAX_QUIC_APP_ERROR_CODE = (std::uint64_t{1} << 62U) - 1U;

/// Directionality of a QUIC stream.
enum class QuicStreamType {
    BIDI,  ///< Bidirectional stream (independent read and write halves).
    UNI,   ///< Unidirectional stream (write-only if local, read-only if peer-initiated).
};

/// Observable lifecycle state of a QUIC stream.
enum class QuicStreamState {
    OPEN,                ///< Active stream (open in its applicable direction(s)).
    HALF_CLOSED_LOCAL,   ///< Bidirectional stream with local write half finished (FIN sent).
    HALF_CLOSED_REMOTE,  ///< Bidirectional stream with peer write half finished (FIN received).
    CLOSED,              ///< Stream cleanly finished in all applicable directions or locally closed.
    RESET,               ///< Stream observed a local or remote reset on at least one direction.
    FAILED,              ///< Underlying QUIC connection failed or closed.
};

/// Failure category for QUIC stream and connection-level stream operations.
///
/// `CONNECTION_FAILED` invalidates the shared QUIC session. All other codes are
/// stream-scoped or operation-scoped and leave the connection usable.
enum class QuicStreamErrorCode {
    CONNECTION_FAILED,          ///< The QUIC connection itself failed or closed.
    STREAM_RESET,               ///< Only this stream was reset or aborted (RESET_STREAM / STOP_SENDING).
    END_OF_STREAM,              ///< Peer sent FIN on the receive side of this stream.
    CLOSED,                     ///< Stream (or its target direction) was locally closed.
    INVALID_STATE,              ///< Caller violated a stream contract (e.g. concurrent reader/writer, wrong direction).
    INCOMING_STREAMS_DISABLED,  ///< Connection policy rejects peer-initiated streams.
    RESPONSE_TOO_LARGE,         ///< Convenience `exchange_stream()` response exceeded the caller's byte limit.
};

/// Structured failure reported by QUIC stream operations.
///
/// `app_error_code()` may be present on `CONNECTION_FAILED` (peer application
/// CONNECTION_CLOSE) and `STREAM_RESET` (RESET_STREAM / STOP_SENDING).
/// `stream_id()` is populated when the failure belongs to a concrete stream.
class QuicStreamError {
public:
    [[nodiscard]] static constexpr QuicStreamError connection_failed(
        const std::optional<std::uint64_t> app_error_code = std::nullopt,
        const std::optional<std::uint64_t> stream_id = std::nullopt) noexcept {
        return QuicStreamError{QuicStreamErrorCode::CONNECTION_FAILED, app_error_code, stream_id};
    }

    [[nodiscard]] static constexpr QuicStreamError stream_reset(
        const std::optional<std::uint64_t> app_error_code = std::nullopt,
        const std::optional<std::uint64_t> stream_id = std::nullopt) noexcept {
        return QuicStreamError{QuicStreamErrorCode::STREAM_RESET, app_error_code, stream_id};
    }

    [[nodiscard]] static constexpr QuicStreamError end_of_stream(
        const std::optional<std::uint64_t> stream_id = std::nullopt) noexcept {
        return QuicStreamError{QuicStreamErrorCode::END_OF_STREAM, std::nullopt, stream_id};
    }

    [[nodiscard]] static constexpr QuicStreamError closed(
        const std::optional<std::uint64_t> stream_id = std::nullopt) noexcept {
        return QuicStreamError{QuicStreamErrorCode::CLOSED, std::nullopt, stream_id};
    }

    [[nodiscard]] static constexpr QuicStreamError invalid_state(
        const std::optional<std::uint64_t> stream_id = std::nullopt) noexcept {
        return QuicStreamError{QuicStreamErrorCode::INVALID_STATE, std::nullopt, stream_id};
    }

    [[nodiscard]] static constexpr QuicStreamError incoming_streams_disabled() noexcept {
        return QuicStreamError{QuicStreamErrorCode::INCOMING_STREAMS_DISABLED, std::nullopt, std::nullopt};
    }

    [[nodiscard]] static constexpr QuicStreamError response_too_large(
        const std::optional<std::uint64_t> stream_id = std::nullopt) noexcept {
        return QuicStreamError{QuicStreamErrorCode::RESPONSE_TOO_LARGE, std::nullopt, stream_id};
    }

    [[nodiscard]] constexpr QuicStreamErrorCode code() const noexcept { return code_; }

    [[nodiscard]] constexpr std::optional<std::uint64_t> app_error_code() const noexcept { return app_error_code_; }

    [[nodiscard]] constexpr std::optional<std::uint64_t> stream_id() const noexcept { return stream_id_; }

    [[nodiscard]] bool operator==(const QuicStreamError&) const noexcept = default;

private:
    constexpr QuicStreamError(const QuicStreamErrorCode code, const std::optional<std::uint64_t> app_error_code,
                              const std::optional<std::uint64_t> stream_id) noexcept
        : code_(code), app_error_code_(app_error_code), stream_id_(stream_id) {}

    QuicStreamErrorCode code_;
    std::optional<std::uint64_t> app_error_code_;
    std::optional<std::uint64_t> stream_id_;
};

/// A single bidirectional or unidirectional stream on a QuicConnection.
///
/// Ownership & lifetime: borrows its parent QuicConnection. The parent
/// connection MUST outlive every QuicStream and every pending stream operation,
/// and each QuicStream MUST outlive every pending operation (`read_some()`,
/// `send_some()`, `finish()`, `reset()`, `read_exact()`, `send_all()`) invoked
/// on it. Calling `close()` or `reset()` wakes parked operations, but callers
/// MUST allow those tasks to unwind before destroying the QuicStream;
/// destroying a stream with an active operation terminates in production (with
/// an assertion for Debug diagnosis).
/// Non-movable so `this` remains stable across coroutine suspensions.
/// Concurrency & directionality: loop thread only; at most one pending
/// `read_some()` and at most one pending `send_some()` may run concurrently on
/// the same stream. `finish()` serializes with `send_some()`. Peer
/// `RESET_STREAM` aborts only the receive half and peer `STOP_SENDING` aborts
/// only the send half; once all applicable directions have terminated (clean
/// FIN or remote reset), the stream releases its transport handle automatically.
/// `reset()` and `close()` wake pending readers and writers. Cancellation
/// throws `coro::Cancelled`; deadlines are carried by the caller's cancel scope.
/// When a blocked write (`send_some()` or `send_all_and_finish()`) is cancelled
/// while waiting for flow-control credit, partial-write-capable transports
/// leave the stream reusable for a subsequent retry with any buffer (no bytes
/// from the cancelled call are reported), whereas a transport that cannot
/// guarantee safe retry resets and releases the stream (aborting both halves)
/// so the shared connection is not poisoned.
class QuicStream {
public:
    QuicStream() = default;
    QuicStream(const QuicStream&) = delete;
    QuicStream& operator=(const QuicStream&) = delete;
    QuicStream(QuicStream&&) = delete;
    QuicStream& operator=(QuicStream&&) = delete;
    virtual ~QuicStream() = default;

    /// Read at least one byte into @p buffer. An empty buffer performs a
    /// cancellation checkpoint, validates stream direction/lifecycle/connection
    /// state, and returns 0 without I/O when the receive half is open on a
    /// healthy connection. Peer FIN yields `END_OF_STREAM`.
    [[nodiscard]] virtual coro::Task<std::expected<std::size_t, QuicStreamError>> read_some(
        std::span<std::uint8_t> buffer) = 0;

    /// Write at least one byte from @p data. An empty span performs a
    /// cancellation checkpoint, validates stream direction/lifecycle/connection
    /// state, and returns 0 without I/O when the send half is open on a healthy
    /// connection.
    [[nodiscard]] virtual coro::Task<std::expected<std::size_t, QuicStreamError>> send_some(
        std::span<const std::uint8_t> data) = 0;

    /// Conclude the local write half (send FIN). Idempotent once finished;
    /// leaves the receive half of a bidirectional stream open.
    [[nodiscard]] virtual coro::Task<std::expected<void, QuicStreamError>> finish() = 0;

    /// Write every byte of @p data and conclude the local write half (send FIN).
    ///
    /// Default implementation calls `send_all(data)` followed by `finish()`;
    /// transports supporting atomic write+FIN (such as OpenSSL >= 3.3) override
    /// this to avoid an extra event cycle and datagram.
    [[nodiscard]] virtual coro::Task<std::expected<void, QuicStreamError>> send_all_and_finish(
        std::span<const std::uint8_t> data);

    /// Reset the local send side with `RESET_STREAM` using @p app_error_code
    /// and release this stream without closing the underlying connection, waking
    /// any pending reader or writer.
    ///
    /// Failure: returns `INVALID_STATE` if @p app_error_code exceeds
    /// `MAX_QUIC_APP_ERROR_CODE`, or if this stream has no open local send side
    /// (peer-initiated unidirectional streams or streams whose write half has
    /// already concluded via `finish()`; use `close()` to abandon receive-only
    /// streams).
    [[nodiscard]] virtual coro::Task<std::expected<void, QuicStreamError>> reset(std::uint64_t app_error_code) = 0;

    /// Release this stream locally and wake any pending reader or writer.
    /// Idempotent; never throws.
    virtual void close() noexcept = 0;

    /// QUIC stream identifier assigned by the transport.
    [[nodiscard]] virtual std::uint64_t id() const noexcept = 0;

    /// Stream directionality (BIDI or UNI).
    [[nodiscard]] virtual QuicStreamType type() const noexcept = 0;

    /// Observable lifecycle state of this stream.
    [[nodiscard]] virtual QuicStreamState state() const noexcept = 0;

    /// True while this stream is still active on a healthy connection.
    [[nodiscard]] virtual bool connected() const noexcept = 0;

    /// Read exactly `buffer.size()` bytes by looping `read_some()`.
    [[nodiscard]] coro::Task<std::expected<void, QuicStreamError>> read_exact(std::span<std::uint8_t> buffer);

    /// Write every byte of `data` by looping `send_some()`.
    [[nodiscard]] coro::Task<std::expected<void, QuicStreamError>> send_all(std::span<const std::uint8_t> data);
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_STREAM_H
