//
// net — explicit state machine for OpenSslQuicStream half-close, reset, and
// connection-binding lifecycles.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_STREAM_STATE_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_STREAM_STATE_H

#include <cstdint>
#include <optional>

#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/transport/quic_stream.h"

#include "config_cmake.h"

namespace net::quic::detail {

#if YADDNSC_HAS_QUIC

enum class ReadSide : std::uint8_t { OPEN, REMOTE_FIN, RESET_REMOTE, DISABLED };
enum class WriteSide : std::uint8_t { OPEN, LOCAL_FIN, RESET_REMOTE, DISABLED };

/// Stream-wide lifecycle status.
///
/// Observable precedence:
///   LOCAL_CLOSED > LOCAL_RESET > directional FIN/RESET > CONNECTION_FAILED > ACTIVE.
enum class StreamLifecycle : std::uint8_t {
    ACTIVE,
    CONNECTION_FAILED,
    LOCAL_RESET,
    LOCAL_CLOSED,
};

/// Registration relationship between a stream and its parent connection.
///
/// Callers synchronize this state explicitly with `StreamRegistry` so
/// `StreamState` stays dependency-free and unit-testable: call
/// `mark_registered()` after `attach_stream()`, `on_connection_teardown()`
/// during `teardown_all()`, and drive `unregister_stream()` /
/// `release_stale_failed_stream()` from `take_detach_actions()`.
enum class ConnectionBinding : std::uint8_t {
    DETACHED,
    REGISTERED,
    STALE_FAILED_COUNTED,
};

/// Whether cancelling a blocked write can safely retry on the same stream.
enum class WriteCancelPolicy : std::uint8_t {
    RETRY_SAFE,
    RESET_STREAM,
};

/// Pure state machine governing a single QUIC stream's directional halves,
/// lifecycle status, error codes, and parent connection registration state.
class StreamState {
public:
    class DirectionGuard {
    public:
        DirectionGuard(StreamState& state, StreamDirection dir) noexcept;
        ~DirectionGuard() noexcept;

        DirectionGuard(const DirectionGuard&) = delete;
        DirectionGuard& operator=(const DirectionGuard&) = delete;
        DirectionGuard(DirectionGuard&&) = delete;
        DirectionGuard& operator=(DirectionGuard&&) = delete;

        void release() noexcept;

    private:
        bool* flag_;
    };

    struct DetachActions {
        bool unregister{false};
        bool release_stale_failed{false};
    };

    StreamState(std::uint64_t id, QuicStreamType type, bool is_local, WriteCancelPolicy cancel_policy) noexcept;

    [[nodiscard]] std::uint64_t id() const noexcept { return id_; }

    [[nodiscard]] QuicStreamType type() const noexcept { return type_; }

    [[nodiscard]] StreamLifecycle lifecycle() const noexcept { return lifecycle_; }

    [[nodiscard]] ConnectionBinding binding() const noexcept { return binding_; }

    [[nodiscard]] WriteCancelPolicy cancel_policy() const noexcept { return cancel_policy_; }

    [[nodiscard]] bool read_in_progress() const noexcept { return read_.in_progress; }

    [[nodiscard]] bool write_in_progress() const noexcept { return write_.in_progress; }

    [[nodiscard]] bool any_op_in_progress() const noexcept { return read_.in_progress || write_.in_progress; }

    [[nodiscard]] bool can_read() const noexcept { return read_.side != ReadSide::DISABLED; }

    [[nodiscard]] bool can_write() const noexcept { return write_.side != WriteSide::DISABLED; }

    [[nodiscard]] bool write_open() const noexcept { return write_.side == WriteSide::OPEN; }

    [[nodiscard]] bool write_finished() const noexcept { return write_.side == WriteSide::LOCAL_FIN; }

    [[nodiscard]] QuicStreamError connection_failed_error(std::optional<std::uint64_t> conn_app_error) const noexcept;

    [[nodiscard]] bool both_sides_finished() const noexcept;
    [[nodiscard]] bool both_sides_terminated() const noexcept;
    [[nodiscard]] QuicStreamState observable_state(bool conn_connected) const noexcept;
    [[nodiscard]] bool connected(bool conn_connected) const noexcept;

    [[nodiscard]] std::optional<QuicStreamError> check_active_state(StreamDirection dir, bool conn_ok,
                                                                    bool has_ssl) const noexcept;
    [[nodiscard]] std::optional<QuicStreamError> check_read_preconditions(bool conn_ok, bool has_ssl) const noexcept;
    [[nodiscard]] std::optional<QuicStreamError> check_write_preconditions(bool allow_already_finished, bool conn_ok,
                                                                           bool has_ssl) const noexcept;
    [[nodiscard]] std::optional<QuicStreamError> check_reset_preconditions(std::uint64_t app_error_code, bool conn_ok,
                                                                           bool has_ssl) const noexcept;
    [[nodiscard]] std::optional<QuicStreamError> check_wait_failure_lifecycle() const noexcept;

    [[nodiscard]] bool should_reset_on_cancelled_write(bool has_ssl, bool conn_ok) const noexcept;

    void mark_registered() noexcept;

    void on_remote_fin() noexcept;

    void on_remote_read_reset(std::optional<std::uint64_t> app_error_code) noexcept;

    void on_local_fin() noexcept;

    void on_remote_write_reset(std::optional<std::uint64_t> app_error_code) noexcept;
    void on_local_reset(std::uint64_t app_error_code) noexcept;

    /// Transition to LOCAL_CLOSED; returns true on the first close transition.
    bool on_local_close() noexcept;

    void on_connection_failed(std::optional<std::uint64_t> app_error_code) noexcept;

    /// Apply connection teardown and return true if this stream now counts as a
    /// stale failed stream blocking connection reconnect.
    [[nodiscard]] bool on_connection_teardown(std::optional<std::uint64_t> app_error_code,
                                              bool mark_stale_failed) noexcept;

    [[nodiscard]] DetachActions take_detach_actions() noexcept;

private:
    struct ReadHalf {
        ReadSide side{ReadSide::OPEN};
        bool in_progress{false};
        std::optional<std::uint64_t> reset_code{};
    };

    struct WriteHalf {
        WriteSide side{WriteSide::OPEN};
        bool in_progress{false};
        std::optional<std::uint64_t> reset_code{};
    };

    [[nodiscard]] std::optional<QuicStreamError> check_lifecycle_error() const noexcept;

    std::uint64_t id_{0};
    QuicStreamType type_{QuicStreamType::BIDI};
    StreamLifecycle lifecycle_{StreamLifecycle::ACTIVE};
    ConnectionBinding binding_{ConnectionBinding::DETACHED};
    WriteCancelPolicy cancel_policy_{WriteCancelPolicy::RESET_STREAM};
    ReadHalf read_{};
    WriteHalf write_{};
    std::optional<std::uint64_t> terminal_code_{};
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace net::quic::detail

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_STREAM_STATE_H
