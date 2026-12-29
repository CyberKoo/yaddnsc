//
// net — QUIC stream state machine implementation.
//

#include "stream_state.h"

#include <cassert>

namespace net::quic::detail {

StreamState::DirectionGuard::DirectionGuard(StreamState& state, const StreamDirection dir) noexcept
    : flag_(dir == StreamDirection::READ ? &state.read_.in_progress : &state.write_.in_progress) {
    assert(!*flag_);
    *flag_ = true;
}

StreamState::DirectionGuard::~DirectionGuard() noexcept {
    release();
}

void StreamState::DirectionGuard::release() noexcept {
    if (flag_ != nullptr) {
        *flag_ = false;
        flag_ = nullptr;
    }
}

StreamState::StreamState(const std::uint64_t id, const QuicStreamType type, const bool is_local,
                         const WriteCancelPolicy cancel_policy) noexcept
    : id_(id), type_(type), cancel_policy_(cancel_policy) {
    if (type_ == QuicStreamType::UNI) {
        if (is_local) {
            read_.side = ReadSide::DISABLED;
        } else {
            write_.side = WriteSide::DISABLED;
        }
    }
}

bool StreamState::both_sides_finished() const noexcept {
    const bool read_done = read_.side == ReadSide::REMOTE_FIN || read_.side == ReadSide::DISABLED;
    const bool write_done = write_.side == WriteSide::LOCAL_FIN || write_.side == WriteSide::DISABLED;
    return read_done && write_done;
}

bool StreamState::both_sides_terminated() const noexcept {
    return read_.side != ReadSide::OPEN && write_.side != WriteSide::OPEN;
}

QuicStreamState StreamState::observable_state(const bool conn_connected) const noexcept {
    if (lifecycle_ == StreamLifecycle::LOCAL_CLOSED || both_sides_finished()) {
        return QuicStreamState::CLOSED;
    }
    if (lifecycle_ == StreamLifecycle::LOCAL_RESET || read_.side == ReadSide::RESET_REMOTE ||
        write_.side == WriteSide::RESET_REMOTE) {
        return QuicStreamState::RESET;
    }
    if (lifecycle_ == StreamLifecycle::CONNECTION_FAILED || !conn_connected) {
        return QuicStreamState::FAILED;
    }
    if (type_ == QuicStreamType::BIDI) {
        if (write_.side == WriteSide::LOCAL_FIN && read_.side == ReadSide::OPEN) {
            return QuicStreamState::HALF_CLOSED_LOCAL;
        }
        if (read_.side == ReadSide::REMOTE_FIN && write_.side == WriteSide::OPEN) {
            return QuicStreamState::HALF_CLOSED_REMOTE;
        }
    }
    return QuicStreamState::OPEN;
}

bool StreamState::connected(const bool conn_connected) const noexcept {
    const QuicStreamState current = observable_state(conn_connected);
    return (current == QuicStreamState::OPEN || current == QuicStreamState::HALF_CLOSED_LOCAL ||
            current == QuicStreamState::HALF_CLOSED_REMOTE) &&
           conn_connected;
}

std::optional<QuicStreamError> StreamState::check_lifecycle_error() const noexcept {
    switch (lifecycle_) {
        case StreamLifecycle::LOCAL_CLOSED:
            return QuicStreamError::closed(id_);
        case StreamLifecycle::LOCAL_RESET:
            return QuicStreamError::stream_reset(terminal_code_, id_);
        case StreamLifecycle::CONNECTION_FAILED:
            return QuicStreamError::connection_failed(terminal_code_, id_);
        case StreamLifecycle::ACTIVE:
            return std::nullopt;
    }
    return std::nullopt;
}

QuicStreamError StreamState::connection_failed_error(const std::optional<std::uint64_t> conn_app_error) const noexcept {
    if (lifecycle_ == StreamLifecycle::CONNECTION_FAILED && terminal_code_.has_value()) {
        return QuicStreamError::connection_failed(terminal_code_, id_);
    }
    return QuicStreamError::connection_failed(conn_app_error, id_);
}

std::optional<QuicStreamError> StreamState::check_active_state(const StreamDirection dir, const bool conn_ok,
                                                               const bool has_ssl) const noexcept {
    if (const auto err = check_lifecycle_error()) {
        return err;
    }
    if (dir == StreamDirection::READ) {
        if (read_.side == ReadSide::RESET_REMOTE) {
            return QuicStreamError::stream_reset(read_.reset_code, id_);
        }
        if (read_.side == ReadSide::REMOTE_FIN) {
            return QuicStreamError::end_of_stream(id_);
        }
    } else {
        if (write_.side == WriteSide::RESET_REMOTE) {
            return QuicStreamError::stream_reset(write_.reset_code, id_);
        }
        if (write_.side == WriteSide::LOCAL_FIN) {
            return QuicStreamError::closed(id_);
        }
    }
    if (!conn_ok || !has_ssl) {
        return QuicStreamError::connection_failed(std::nullopt, id_);
    }
    return std::nullopt;
}

std::optional<QuicStreamError> StreamState::check_read_preconditions(const bool conn_ok,
                                                                     const bool has_ssl) const noexcept {
    if (read_.in_progress || !can_read()) {
        return QuicStreamError::invalid_state(id_);
    }
    if (lifecycle_ == StreamLifecycle::LOCAL_CLOSED) {
        return QuicStreamError::closed(id_);
    }
    if (lifecycle_ == StreamLifecycle::LOCAL_RESET) {
        return QuicStreamError::stream_reset(terminal_code_, id_);
    }
    if (read_.side == ReadSide::RESET_REMOTE) {
        return QuicStreamError::stream_reset(read_.reset_code, id_);
    }
    if (read_.side == ReadSide::REMOTE_FIN) {
        return QuicStreamError::end_of_stream(id_);
    }
    if (lifecycle_ == StreamLifecycle::CONNECTION_FAILED || !conn_ok || !has_ssl) {
        return QuicStreamError::connection_failed(terminal_code_, id_);
    }
    return std::nullopt;
}

std::optional<QuicStreamError> StreamState::check_write_preconditions(const bool allow_already_finished,
                                                                      const bool conn_ok,
                                                                      const bool has_ssl) const noexcept {
    if (write_.in_progress || !can_write()) {
        return QuicStreamError::invalid_state(id_);
    }
    if (lifecycle_ == StreamLifecycle::LOCAL_CLOSED) {
        return QuicStreamError::closed(id_);
    }
    if (lifecycle_ == StreamLifecycle::LOCAL_RESET) {
        return QuicStreamError::stream_reset(terminal_code_, id_);
    }
    if (write_.side == WriteSide::RESET_REMOTE) {
        return QuicStreamError::stream_reset(write_.reset_code, id_);
    }
    if (write_.side == WriteSide::LOCAL_FIN && !allow_already_finished) {
        return QuicStreamError::closed(id_);
    }
    if (write_.side != WriteSide::LOCAL_FIN &&
        (lifecycle_ == StreamLifecycle::CONNECTION_FAILED || !conn_ok || !has_ssl)) {
        return QuicStreamError::connection_failed(terminal_code_, id_);
    }
    return std::nullopt;
}

std::optional<QuicStreamError> StreamState::check_reset_preconditions(const std::uint64_t app_error_code,
                                                                      const bool conn_ok,
                                                                      const bool has_ssl) const noexcept {
    if (app_error_code > MAX_QUIC_APP_ERROR_CODE) {
        return QuicStreamError::invalid_state(id_);
    }
    if (lifecycle_ == StreamLifecycle::LOCAL_CLOSED || both_sides_finished()) {
        return QuicStreamError::closed(id_);
    }
    if (lifecycle_ == StreamLifecycle::LOCAL_RESET) {
        return QuicStreamError::stream_reset(terminal_code_, id_);
    }
    if (write_.side == WriteSide::RESET_REMOTE) {
        return QuicStreamError::stream_reset(write_.reset_code, id_);
    }
    if (write_.side != WriteSide::OPEN) {
        return QuicStreamError::invalid_state(id_);
    }
    if (lifecycle_ == StreamLifecycle::CONNECTION_FAILED || !conn_ok || !has_ssl) {
        return QuicStreamError::connection_failed(terminal_code_, id_);
    }
    return std::nullopt;
}

std::optional<QuicStreamError> StreamState::check_wait_failure_lifecycle() const noexcept {
    if (lifecycle_ == StreamLifecycle::LOCAL_CLOSED) {
        return QuicStreamError::closed(id_);
    }
    if (lifecycle_ == StreamLifecycle::LOCAL_RESET) {
        return QuicStreamError::stream_reset(terminal_code_, id_);
    }
    return std::nullopt;
}

bool StreamState::should_reset_on_cancelled_write(const bool has_ssl, const bool conn_ok) const noexcept {
    return cancel_policy_ == WriteCancelPolicy::RESET_STREAM && has_ssl && lifecycle_ == StreamLifecycle::ACTIVE &&
           conn_ok;
}

void StreamState::mark_registered() noexcept {
    assert(binding_ == ConnectionBinding::DETACHED);
    binding_ = ConnectionBinding::REGISTERED;
}

void StreamState::on_remote_fin() noexcept {
    assert(read_.side == ReadSide::OPEN);
    read_.side = ReadSide::REMOTE_FIN;
}

void StreamState::on_remote_read_reset(const std::optional<std::uint64_t> app_error_code) noexcept {
    assert(read_.side == ReadSide::OPEN);
    read_.side = ReadSide::RESET_REMOTE;
    read_.reset_code = app_error_code;
}

void StreamState::on_local_fin() noexcept {
    assert(write_.side == WriteSide::OPEN);
    write_.side = WriteSide::LOCAL_FIN;
}

void StreamState::on_remote_write_reset(const std::optional<std::uint64_t> app_error_code) noexcept {
    assert(write_.side == WriteSide::OPEN);
    write_.side = WriteSide::RESET_REMOTE;
    write_.reset_code = app_error_code;
}

void StreamState::on_local_reset(const std::uint64_t app_error_code) noexcept {
    assert(lifecycle_ != StreamLifecycle::LOCAL_CLOSED);
    lifecycle_ = StreamLifecycle::LOCAL_RESET;
    terminal_code_ = app_error_code;
}

bool StreamState::on_local_close() noexcept {
    if (lifecycle_ == StreamLifecycle::LOCAL_CLOSED) {
        return false;
    }
    lifecycle_ = StreamLifecycle::LOCAL_CLOSED;
    terminal_code_.reset();
    return true;
}

void StreamState::on_connection_failed(const std::optional<std::uint64_t> app_error_code) noexcept {
    if (lifecycle_ == StreamLifecycle::LOCAL_CLOSED || lifecycle_ == StreamLifecycle::LOCAL_RESET ||
        both_sides_terminated()) {
        return;
    }
    lifecycle_ = StreamLifecycle::CONNECTION_FAILED;
    if (app_error_code.has_value() && !terminal_code_.has_value()) {
        terminal_code_ = app_error_code;
    }
}

bool StreamState::on_connection_teardown(const std::optional<std::uint64_t> app_error_code,
                                         const bool mark_stale_failed) noexcept {
    on_connection_failed(app_error_code);
    if (mark_stale_failed && lifecycle_ == StreamLifecycle::CONNECTION_FAILED && !both_sides_terminated()) {
        binding_ = ConnectionBinding::STALE_FAILED_COUNTED;
        return true;
    }
    binding_ = ConnectionBinding::DETACHED;
    return false;
}

StreamState::DetachActions StreamState::take_detach_actions() noexcept {
    const DetachActions actions{
        .unregister = binding_ == ConnectionBinding::REGISTERED,
        .release_stale_failed = binding_ == ConnectionBinding::STALE_FAILED_COUNTED,
    };
    binding_ = ConnectionBinding::DETACHED;
    return actions;
}

}  // namespace net::quic::detail
