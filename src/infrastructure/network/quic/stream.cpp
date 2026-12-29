//
// net — OpenSslQuicStream implementation.
//

#include "stream.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <optional>
#include <span>
#include <utility>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include "coro/checkpoint.hpp"
#include "coro/task.hpp"
#include "infrastructure/network/quic/connection.h"
#include "infrastructure/network/quic/detail/ssl_error_log.h"
#include "infrastructure/network/quic/detail/stream_state.h"
#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/tls/detail/ssl_util.h"

namespace net {
namespace {

using StreamState = quic::detail::StreamState;

[[nodiscard]] quic::detail::WriteCancelPolicy detect_cancel_policy(ssl_st* stream) noexcept {
    if (stream == nullptr) {
        return quic::detail::WriteCancelPolicy::RESET_STREAM;
    }
    SSL_set_mode(stream, SSL_MODE_ENABLE_PARTIAL_WRITE);
    return (SSL_get_mode(stream) & SSL_MODE_ENABLE_PARTIAL_WRITE) != 0 ? quic::detail::WriteCancelPolicy::RETRY_SAFE
                                                                       : quic::detail::WriteCancelPolicy::RESET_STREAM;
}

void reset_stream_send_side(ssl_st* stream, const std::uint64_t error_code) noexcept {
    if (stream == nullptr) {
        return;
    }
    const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = error_code};
    if (SSL_stream_reset(stream, &reset_args, sizeof(reset_args)) != 1) {
        ERR_clear_error();
    }
}

}  // namespace

class OpenSslQuicStream::CancelledWriteGuard {
public:
    explicit CancelledWriteGuard(OpenSslQuicStream& stream) noexcept : stream_(stream) {}

    ~CancelledWriteGuard() noexcept {
        if (retry_pending_) {
            stream_.reset_for_unsafe_cancelled_write();
        }
    }

    void set_retry_pending(const bool pending) noexcept { retry_pending_ = pending; }

    CancelledWriteGuard(const CancelledWriteGuard&) = delete;
    CancelledWriteGuard& operator=(const CancelledWriteGuard&) = delete;
    CancelledWriteGuard(CancelledWriteGuard&&) = delete;
    CancelledWriteGuard& operator=(CancelledWriteGuard&&) = delete;

private:
    OpenSslQuicStream& stream_;
    bool retry_pending_{false};
};

class OpenSslQuicStream::StreamOpGuard {
public:
    StreamOpGuard(OpenSslQuicStream& stream, const quic::StreamDirection dir) noexcept
        : stream_(stream), op_guard_(stream.conn_), dir_guard_(stream.state_, dir) {}

    ~StreamOpGuard() noexcept {
        dir_guard_.release();
        stream_.maybe_release_terminal_stream(!stream_.state_.any_op_in_progress());
    }

    StreamOpGuard(const StreamOpGuard&) = delete;
    StreamOpGuard& operator=(const StreamOpGuard&) = delete;
    StreamOpGuard(StreamOpGuard&&) = delete;
    StreamOpGuard& operator=(StreamOpGuard&&) = delete;

private:
    OpenSslQuicStream& stream_;
    OpenSslQuicConnection::ActiveOpGuard op_guard_;
    StreamState::DirectionGuard dir_guard_;
};

OpenSslQuicStream::OpenSslQuicStream(quic::detail::StreamPasskey, OpenSslQuicConnection& connection,
                                     detail::SslPtr stream, const std::uint64_t id, const QuicStreamType type,
                                     const bool is_local)
    : conn_(connection), stream_(std::move(stream)), state_(id, type, is_local, detect_cancel_policy(stream_.get())) {
    conn_.attach_stream(id, *this);
    state_.mark_registered();
}

OpenSslQuicStream::~OpenSslQuicStream() noexcept {
    assert(!state_.any_op_in_progress() && "QuicStream destroyed while a stream operation is still in progress");
    if (state_.any_op_in_progress()) {
        std::terminate();
    }
    close();
    conn_.on_stream_destroyed();
}

QuicStreamError OpenSslQuicStream::make_connection_failed_error() const noexcept {
    return state_.connection_failed_error(conn_.close_app_error());
}

std::optional<QuicStreamError> OpenSslQuicStream::resolve_state_error(
    std::optional<QuicStreamError> err) const noexcept {
    if (err.has_value() && err->code() == QuicStreamErrorCode::CONNECTION_FAILED &&
        !err->app_error_code().has_value()) {
        return make_connection_failed_error();
    }
    return err;
}

void OpenSslQuicStream::maybe_release_terminal_stream(const bool allow_release) noexcept {
    if (!allow_release || !state_.both_sides_terminated()) {
        return;
    }
    if (stream_) {
        stream_.reset();
    }
    detach_from_connection();
}

void OpenSslQuicStream::detach_from_connection() noexcept {
    const auto actions = state_.take_detach_actions();
    if (actions.unregister) {
        conn_.unregister_stream(state_.id(), *this);
    }
    if (actions.release_stale_failed) {
        conn_.release_stale_failed_stream();
    }
}

void OpenSslQuicStream::on_connection_failed(const std::optional<std::uint64_t> app_error_code) noexcept {
    state_.on_connection_failed(app_error_code);
}

bool OpenSslQuicStream::on_connection_teardown(const std::optional<std::uint64_t> app_error_code,
                                               const bool mark_stale_failed) noexcept {
    const bool stale_failed = state_.on_connection_teardown(app_error_code, mark_stale_failed);
    // Free stream SSL before the parent connection frees its SSL handle.
    stream_.reset();
    return stale_failed;
}

QuicStreamState OpenSslQuicStream::state() const noexcept {
    return state_.observable_state(conn_.connected());
}

bool OpenSslQuicStream::connected() const noexcept {
    return state_.connected(conn_.connected());
}

std::optional<QuicStreamError> OpenSslQuicStream::check_active_stream_state(const quic::StreamDirection dir) noexcept {
    return resolve_state_error(state_.check_active_state(dir, conn_.check_connected(), stream_ != nullptr));
}

QuicStreamError OpenSslQuicStream::handle_io_wait_failure() noexcept {
    if (const auto err = state_.check_wait_failure_lifecycle()) {
        return *err;
    }
    const QuicStreamError err = make_connection_failed_error();
    conn_.fail_connection();
    return err;
}

void OpenSslQuicStream::apply_terminal_failure(const quic::StreamDirection dir, const QuicStreamError& err) noexcept {
    if (err.code() == QuicStreamErrorCode::CONNECTION_FAILED) {
        state_.on_connection_failed(err.app_error_code());
        conn_.fail_connection();
    } else if (err.code() == QuicStreamErrorCode::STREAM_RESET) {
        if (dir == quic::StreamDirection::READ) {
            state_.on_remote_read_reset(err.app_error_code());
        } else {
            state_.on_remote_write_reset(err.app_error_code());
        }
    }
}

coro::Task<std::expected<std::size_t, QuicStreamError>> OpenSslQuicStream::read_some(
    const std::span<std::uint8_t> buffer) {
    co_await coro::checkpoint();
    if (const auto err =
            resolve_state_error(state_.check_read_preconditions(conn_.check_connected(), stream_ != nullptr))) {
        co_return std::unexpected(*err);
    }
    if (buffer.empty()) {
        co_return std::size_t{0};
    }

    const StreamOpGuard op_guard{*this, quic::StreamDirection::READ};

    for (;;) {
        co_await coro::checkpoint();
        if (const auto err = check_active_stream_state(quic::StreamDirection::READ)) {
            co_return std::unexpected(*err);
        }

        ERR_clear_error();
        std::size_t read_bytes = 0;
        const int ok = SSL_read_ex(stream_.get(), buffer.data(), buffer.size(), &read_bytes);
        if (ok == 1 && read_bytes > 0) {
            conn_.flush_if_write_desired();
            co_return read_bytes;
        }

        switch (detail::classify_ssl_error(SSL_get_error(stream_.get(), ok))) {
            case detail::SslWaitAction::END_OF_STREAM:
                state_.on_remote_fin();
                conn_.drive_events();
                co_return std::unexpected(QuicStreamError::end_of_stream(state_.id()));
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                if (auto waited = co_await conn_.wait_for_io(); !waited) {
                    co_return std::unexpected(handle_io_wait_failure());
                }
                break;
            case detail::SslWaitAction::FAILED: {
                const QuicStreamError err =
                    conn_.classify_stream_failure(stream_.get(), quic::StreamDirection::READ, state_.id());
                quic::detail::clear_or_trace_stream_error(state_.id(), "read", err);
                apply_terminal_failure(quic::StreamDirection::READ, err);
                co_return std::unexpected(err);
            }
        }
    }
}

void OpenSslQuicStream::complete_local_fin() noexcept {
    state_.on_local_fin();
    conn_.drive_events();
}

std::optional<QuicStreamError> OpenSslQuicStream::handle_write_terminal_error(const char* op_name,
                                                                              const bool concluding,
                                                                              const bool allow_already_finished) {
    const QuicStreamError err =
        concluding ? conn_.classify_conclude_failure(stream_.get(), state_.id())
                   : conn_.classify_stream_failure(stream_.get(), quic::StreamDirection::WRITE, state_.id());
    quic::detail::clear_or_trace_stream_error(state_.id(), op_name, err);
    if (allow_already_finished && err.code() == QuicStreamErrorCode::CLOSED &&
        SSL_get_stream_write_state(stream_.get()) == SSL_STREAM_STATE_FINISHED) {
        return std::nullopt;
    }
    apply_terminal_failure(quic::StreamDirection::WRITE, err);
    return err;
}

OpenSslQuicStream::WriteAttemptResult OpenSslQuicStream::attempt_write(const std::span<const std::uint8_t> data,
                                                                       [[maybe_unused]] const bool conclude,
                                                                       CancelledWriteGuard& retry_guard) {
    ERR_clear_error();
    std::size_t written = 0;
#ifdef SSL_WRITE_FLAG_CONCLUDE
    const int ok = conclude ? SSL_write_ex2(stream_.get(), data.data(), data.size(), SSL_WRITE_FLAG_CONCLUDE, &written)
                            : SSL_write_ex(stream_.get(), data.data(), data.size(), &written);
#else
    const int ok = SSL_write_ex(stream_.get(), data.data(), data.size(), &written);
#endif
    if (ok == 1) {
        retry_guard.set_retry_pending(false);
        if (written > 0) {
            return {.status = WriteAttemptStatus::PROGRESSED, .written = written};
        }
        SPDLOG_TRACE("QUIC stream {} write made no progress with {} bytes remaining; retrying after I/O", state_.id(),
                     data.size());
        return {.status = WriteAttemptStatus::WAIT_IO};
    }

    switch (detail::classify_ssl_error(SSL_get_error(stream_.get(), ok))) {
        case detail::SslWaitAction::WAIT_READ:
        case detail::SslWaitAction::WAIT_WRITE:
            retry_guard.set_retry_pending(true);
            return {.status = WriteAttemptStatus::WAIT_IO};
        case detail::SslWaitAction::END_OF_STREAM:
        case detail::SslWaitAction::FAILED:
            retry_guard.set_retry_pending(false);
            return {.status = WriteAttemptStatus::FAILED, .error = handle_write_terminal_error("write", conclude)};
    }
    retry_guard.set_retry_pending(false);
    return {.status = WriteAttemptStatus::FAILED, .error = make_connection_failed_error()};
}

void OpenSslQuicStream::reset_for_unsafe_cancelled_write() noexcept {
    // Fallback for OpenSSL builds (e.g. 3.2.0/3.2.1 before PR #23581) where
    // SSL_MODE_ENABLE_PARTIAL_WRITE could not be verified on the stream object:
    // reset and release the stream so a stale AON write state cannot trigger
    // SSL_R_BAD_WRITE_RETRY and tear down the shared connection on retry.
    if (!state_.should_reset_on_cancelled_write(stream_ != nullptr, conn_.check_connected())) {
        return;
    }
    const std::uint64_t cancel_code = conn_.app_errors().stream_cancel;
    reset_stream_send_side(stream_.get(), cancel_code);
    state_.on_local_reset(cancel_code);
    stream_.reset();
    detach_from_connection();
    conn_.drive_events();
}

coro::Task<std::expected<std::size_t, QuicStreamError>> OpenSslQuicStream::send_some(
    const std::span<const std::uint8_t> data) {
    co_await coro::checkpoint();
    if (const auto err = resolve_state_error(state_.check_write_preconditions(
            /*allow_already_finished=*/false, conn_.check_connected(), stream_ != nullptr))) {
        co_return std::unexpected(*err);
    }
    if (data.empty()) {
        co_return std::size_t{0};
    }

    const StreamOpGuard op_guard{*this, quic::StreamDirection::WRITE};
    CancelledWriteGuard retry_guard{*this};

    for (;;) {
        co_await coro::checkpoint();
        if (const auto err = check_active_stream_state(quic::StreamDirection::WRITE)) {
            retry_guard.set_retry_pending(false);
            co_return std::unexpected(*err);
        }

        const WriteAttemptResult step = attempt_write(data, /*conclude=*/false, retry_guard);
        if (step.status == WriteAttemptStatus::PROGRESSED) {
            conn_.drive_events();
            co_return step.written;
        }
        if (step.status == WriteAttemptStatus::FAILED) {
            co_return std::unexpected(*step.error);
        }
        if (auto waited = co_await conn_.wait_for_io(); !waited) {
            retry_guard.set_retry_pending(false);
            co_return std::unexpected(handle_io_wait_failure());
        }
    }
}

coro::Task<std::expected<void, QuicStreamError>> OpenSslQuicStream::send_all_and_finish(
    [[maybe_unused]] const std::span<const std::uint8_t> data) {
#ifdef SSL_WRITE_FLAG_CONCLUDE
    co_await coro::checkpoint();
    if (const auto err = resolve_state_error(state_.check_write_preconditions(
            /*allow_already_finished=*/data.empty(), conn_.check_connected(), stream_ != nullptr))) {
        co_return std::unexpected(*err);
    }
    if (data.empty()) {
        co_return co_await finish();
    }

    const StreamOpGuard op_guard{*this, quic::StreamDirection::WRITE};
    CancelledWriteGuard retry_guard{*this};
    std::span<const std::uint8_t> remaining = data;

    for (;;) {
        co_await coro::checkpoint();
        if (const auto err = check_active_stream_state(quic::StreamDirection::WRITE)) {
            retry_guard.set_retry_pending(false);
            co_return std::unexpected(*err);
        }

        const WriteAttemptResult step = attempt_write(remaining, /*conclude=*/true, retry_guard);
        if (step.status == WriteAttemptStatus::PROGRESSED) {
            assert(step.written <= remaining.size());
            if (step.written == remaining.size()) {
                complete_local_fin();
                co_return {};
            }
            conn_.drive_events();
            remaining = remaining.subspan(step.written);
            continue;
        }
        if (step.status == WriteAttemptStatus::FAILED) {
            co_return std::unexpected(*step.error);
        }
        if (auto waited = co_await conn_.wait_for_io(); !waited) {
            retry_guard.set_retry_pending(false);
            co_return std::unexpected(handle_io_wait_failure());
        }
    }
#else
    co_return co_await QuicStream::send_all_and_finish(data);
#endif
}

coro::Task<std::expected<void, QuicStreamError>> OpenSslQuicStream::finish() {
    co_await coro::checkpoint();
    if (const auto err = resolve_state_error(state_.check_write_preconditions(
            /*allow_already_finished=*/true, conn_.check_connected(), stream_ != nullptr))) {
        co_return std::unexpected(*err);
    }
    if (state_.write_finished()) {
        co_return {};
    }

    const StreamOpGuard op_guard{*this, quic::StreamDirection::WRITE};

    for (;;) {
        co_await coro::checkpoint();
        if (const auto err = check_active_stream_state(quic::StreamDirection::WRITE)) {
            co_return std::unexpected(*err);
        }

        ERR_clear_error();
        const int ok = SSL_stream_conclude(stream_.get(), 0);
        if (ok == 1) {
            complete_local_fin();
            co_return {};
        }

        switch (detail::classify_ssl_error(SSL_get_error(stream_.get(), ok))) {
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                if (auto waited = co_await conn_.wait_for_io(); !waited) {
                    co_return std::unexpected(handle_io_wait_failure());
                }
                break;
            case detail::SslWaitAction::END_OF_STREAM:
            case detail::SslWaitAction::FAILED:
                if (const auto err = handle_write_terminal_error("finish", /*concluding=*/true,
                                                                 /*allow_already_finished=*/true)) {
                    co_return std::unexpected(*err);
                }
                complete_local_fin();
                co_return {};
        }
    }
}

coro::Task<std::expected<void, QuicStreamError>> OpenSslQuicStream::reset(const std::uint64_t app_error_code) {
    co_await coro::checkpoint();
    if (const auto err = resolve_state_error(
            state_.check_reset_preconditions(app_error_code, conn_.check_connected(), stream_ != nullptr))) {
        co_return std::unexpected(*err);
    }

    ERR_clear_error();
    const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = app_error_code};
    if (SSL_stream_reset(stream_.get(), &reset_args, sizeof(reset_args)) != 1) {
        const QuicStreamError err =
            conn_.classify_stream_failure(stream_.get(), quic::StreamDirection::WRITE, state_.id());
        quic::detail::clear_or_trace_stream_error(state_.id(), "reset", err);
        apply_terminal_failure(quic::StreamDirection::WRITE, err);
        maybe_release_terminal_stream(!state_.any_op_in_progress());
        if (err.code() == QuicStreamErrorCode::STREAM_RESET && state_.any_op_in_progress()) {
            conn_.wake_io();
        }
        co_return std::unexpected(err);
    }

    state_.on_local_reset(app_error_code);
    stream_.reset();
    detach_from_connection();
    conn_.drive_events();
    co_return {};
}

void OpenSslQuicStream::close() noexcept {
    if (!state_.on_local_close()) {
        detach_from_connection();
        return;
    }
    if (stream_) {
        if (state_.write_open() && conn_.connected()) {
            reset_stream_send_side(stream_.get(), conn_.app_errors().stream_cancel);
        }
        stream_.reset();
        conn_.drive_events();
    } else if (state_.any_op_in_progress()) {
        conn_.wake_io();
    }
    detach_from_connection();
}

}  // namespace net
