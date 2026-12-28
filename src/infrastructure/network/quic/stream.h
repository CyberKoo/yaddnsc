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
/// its parent `OpenSslQuicConnection`. The parent connection MUST outlive every
/// stream instance and every pending stream operation, and this stream MUST
/// outlive every pending operation invoked on it (calling `close()` or
/// `reset()` wakes parked operations, which must unwind before destruction;
/// violating this terminates in production, with an assertion in Debug).
/// During connection teardown, the connection detaches and frees `stream_`
/// before freeing the parent connection `SSL` handle and UDP socket.
/// Thread safety: loop thread only; supports one concurrent reader and one
/// concurrent writer on bidirectional streams.
class OpenSslQuicStream final : public QuicStream {
public:
    OpenSslQuicStream(OpenSslQuicConnection& connection, detail::SslPtr stream, std::uint64_t id, QuicStreamType type,
                      bool is_local) noexcept;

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

    [[nodiscard]] std::uint64_t id() const noexcept override { return id_; }

    [[nodiscard]] QuicStreamType type() const noexcept override { return type_; }

    [[nodiscard]] QuicStreamState state() const noexcept override;

    [[nodiscard]] bool connected() const noexcept override;

private:
    friend class OpenSslQuicConnection;

    enum class ReadSide { OPEN, REMOTE_FIN, RESET_REMOTE, DISABLED };
    enum class WriteSide { OPEN, LOCAL_FIN, RESET_REMOTE, DISABLED };
    enum class WriteAttemptStatus { PROGRESSED, WAIT_IO, FAILED };

    struct WriteAttemptResult {
        WriteAttemptStatus status{WriteAttemptStatus::WAIT_IO};
        std::size_t written{0};
        std::optional<QuicStreamError> error{};
    };

    class CancelledWriteGuard;

    void mark_registered() noexcept { registered_ = true; }

    /// Called by the parent connection when it enters CLOSING or FAILED while
    /// active operations may still be unwinding.
    void on_connection_failed(std::optional<std::uint64_t> app_error_code) noexcept;

    /// Called by the parent connection during final teardown to release this
    /// stream's SSL handle before the connection SSL handle is destroyed.
    void on_connection_teardown(std::optional<std::uint64_t> app_error_code, bool mark_stale_failed) noexcept;

    [[nodiscard]] bool can_read() const noexcept { return read_side_ != ReadSide::DISABLED; }

    [[nodiscard]] bool can_write() const noexcept { return write_side_ != WriteSide::DISABLED; }

    [[nodiscard]] bool both_sides_finished() const noexcept;
    [[nodiscard]] bool both_sides_terminated() const noexcept;
    [[nodiscard]] QuicStreamError make_connection_failed_error() const noexcept;
    [[nodiscard]] std::optional<QuicStreamError> check_active_stream_state() noexcept;
    [[nodiscard]] std::optional<QuicStreamError> check_write_preconditions(bool allow_already_finished) noexcept;
    [[nodiscard]] WriteAttemptResult attempt_write(std::span<const std::uint8_t> data, bool conclude,
                                                   CancelledWriteGuard& retry_guard) noexcept;
    [[nodiscard]] QuicStreamError handle_write_wait_failure() noexcept;
    [[nodiscard]] std::optional<QuicStreamError> handle_write_terminal_error(
        const char* op_name, bool concluding, bool allow_already_finished = false) noexcept;
    void complete_local_fin() noexcept;
    void reset_for_unsafe_cancelled_write() noexcept;
    void maybe_release_terminal_stream(bool allow_release) noexcept;
    void detach_from_connection() noexcept;

    OpenSslQuicConnection& conn_;
    detail::SslPtr stream_;
    std::uint64_t id_{0};
    QuicStreamType type_{QuicStreamType::BIDI};
    ReadSide read_side_{ReadSide::OPEN};
    WriteSide write_side_{WriteSide::OPEN};
    bool partial_write_enabled_{false};
    bool read_in_progress_{false};
    bool write_in_progress_{false};
    bool local_closed_{false};
    bool local_reset_{false};
    bool conn_failed_{false};
    bool registered_{false};
    bool counted_as_stale_failed_{false};
    std::optional<std::uint64_t> local_reset_code_{};
    std::optional<std::uint64_t> read_reset_code_{};
    std::optional<std::uint64_t> write_reset_code_{};
    std::optional<std::uint64_t> conn_app_error_{};
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_STREAM_H
