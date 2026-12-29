//
// net — OpenSslQuicStream: first-class OpenSSL >= 3.2 QUIC stream wrapper.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_STREAM_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_STREAM_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "coro/task.hpp"
#include "infrastructure/network/quic/detail/stream_registry.h"
#include "infrastructure/network/quic/detail/stream_state.h"
#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/tls/ssl_handle.h"
#include "infrastructure/network/transport/quic_stream.h"

#include "config_cmake.h"

namespace net {

#if YADDNSC_HAS_QUIC

class OpenSslQuicConnection;

/// OpenSSL QUIC stream implementing `QuicStream` with independent read and
/// write half-close states.
///
/// Ownership & lifetime: owns its `SSL` stream handle (`stream_`) and borrows
/// its parent `OpenSslQuicConnection`. Instances can only be constructed by
/// `OpenSslQuicConnection::wrap_stream()` (via `StreamPasskey`), ensuring every
/// live stream is atomically registered. The parent connection MUST outlive
/// every stream instance and every pending stream operation, and this stream
/// MUST outlive every pending operation invoked on it (calling `close()` or
/// `reset()` wakes parked operations, which must unwind before destruction;
/// violating this terminates in production, with an assertion in Debug).
/// During connection teardown, the connection detaches and frees `stream_`
/// before freeing the parent connection `SSL` handle and UDP socket.
/// Thread safety: loop thread only; supports one concurrent reader and one
/// concurrent writer on bidirectional streams.
class OpenSslQuicStream final : public QuicStream, private quic::detail::ManagedStream {
public:
    OpenSslQuicStream(quic::detail::StreamPasskey, OpenSslQuicConnection& connection, detail::SslPtr stream,
                      std::uint64_t id, QuicStreamType type, bool is_local);

    ~OpenSslQuicStream() noexcept override;

    OpenSslQuicStream(const OpenSslQuicStream&) = delete;
    OpenSslQuicStream& operator=(const OpenSslQuicStream&) = delete;
    OpenSslQuicStream(OpenSslQuicStream&&) = delete;
    OpenSslQuicStream& operator=(OpenSslQuicStream&&) = delete;

    [[nodiscard]] coro::Task<std::expected<std::size_t, QuicStreamError>> read_some(
        std::span<std::uint8_t> buffer) override;

    [[nodiscard]] coro::Task<std::expected<std::size_t, QuicStreamError>> send_some(
        std::span<const std::uint8_t> data) override;

    [[nodiscard]] coro::Task<std::expected<void, QuicStreamError>> send_all_and_finish(
        std::span<const std::uint8_t> data) override;

    [[nodiscard]] coro::Task<std::expected<void, QuicStreamError>> finish() override;

    [[nodiscard]] coro::Task<std::expected<void, QuicStreamError>> reset(std::uint64_t app_error_code) override;

    void close() noexcept override;

    [[nodiscard]] std::uint64_t id() const noexcept override { return state_.id(); }

    [[nodiscard]] QuicStreamType type() const noexcept override { return state_.type(); }

    [[nodiscard]] QuicStreamState state() const noexcept override;

    [[nodiscard]] bool connected() const noexcept override;

private:
    enum class WriteAttemptStatus : std::uint8_t { PROGRESSED, WAIT_IO, FAILED };

    struct WriteAttemptResult {
        WriteAttemptStatus status{WriteAttemptStatus::WAIT_IO};
        std::size_t written{0};
        std::optional<QuicStreamError> error{};
    };

    class CancelledWriteGuard;
    class StreamOpGuard;

    /// Called by the parent connection when it enters CLOSING or FAILED while
    /// active operations may still be unwinding.
    void on_connection_failed(std::optional<std::uint64_t> app_error_code) noexcept override;

    /// Called by the parent connection during final teardown to release this
    /// stream's SSL handle before the connection SSL handle is destroyed.
    /// Returns true if this stream now counts as stale-failed on the connection.
    [[nodiscard]] bool on_connection_teardown(std::optional<std::uint64_t> app_error_code,
                                              bool mark_stale_failed) noexcept override;

    [[nodiscard]] QuicStreamError make_connection_failed_error() const noexcept;
    [[nodiscard]] std::optional<QuicStreamError> resolve_state_error(std::optional<QuicStreamError> err) const noexcept;
    [[nodiscard]] std::optional<QuicStreamError> check_active_stream_state(quic::StreamDirection dir) noexcept;
    [[nodiscard]] QuicStreamError handle_io_wait_failure() noexcept;
    void apply_terminal_failure(quic::StreamDirection dir, const QuicStreamError& err) noexcept;
    [[nodiscard]] WriteAttemptResult attempt_write(std::span<const std::uint8_t> data, bool conclude,
                                                   CancelledWriteGuard& retry_guard);
    [[nodiscard]] std::optional<QuicStreamError> handle_write_terminal_error(const char* op_name, bool concluding,
                                                                             bool allow_already_finished = false);
    void complete_local_fin() noexcept;
    void reset_for_unsafe_cancelled_write() noexcept;
    void maybe_release_terminal_stream(bool allow_release) noexcept;
    void detach_from_connection() noexcept;

    OpenSslQuicConnection& conn_;
    detail::SslPtr stream_;
    quic::detail::StreamState state_;
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_STREAM_H
