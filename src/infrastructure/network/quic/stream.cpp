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
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
#include <string_view>
#endif
#include <utility>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include "coro/checkpoint.hpp"
#include "coro/task.hpp"
#include "infrastructure/network/quic/connection.h"
#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/tls/detail/ssl_util.h"
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/tls/openssl_error.hpp"
#endif

namespace net {
namespace {

class BoolFlagGuard {
public:
    explicit BoolFlagGuard(bool& flag) noexcept : flag_(flag) {
        assert(!flag_);
        flag_ = true;
    }

    ~BoolFlagGuard() noexcept { flag_ = false; }

    BoolFlagGuard(const BoolFlagGuard&) = delete;
    BoolFlagGuard& operator=(const BoolFlagGuard&) = delete;
    BoolFlagGuard(BoolFlagGuard&&) = delete;
    BoolFlagGuard& operator=(BoolFlagGuard&&) = delete;

private:
    bool& flag_;
};

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
[[nodiscard]] constexpr std::string_view stream_error_code_name(const QuicStreamErrorCode code) noexcept {
    switch (code) {
        case QuicStreamErrorCode::CONNECTION_FAILED:
            return "CONNECTION_FAILED";
        case QuicStreamErrorCode::STREAM_RESET:
            return "STREAM_RESET";
        case QuicStreamErrorCode::END_OF_STREAM:
            return "END_OF_STREAM";
        case QuicStreamErrorCode::CLOSED:
            return "CLOSED";
        case QuicStreamErrorCode::INVALID_STATE:
            return "INVALID_STATE";
        case QuicStreamErrorCode::INCOMING_STREAMS_DISABLED:
            return "INCOMING_STREAMS_DISABLED";
        case QuicStreamErrorCode::RESPONSE_TOO_LARGE:
            return "RESPONSE_TOO_LARGE";
    }
    return "UNKNOWN";
}
#endif

void clear_or_trace_stream_error([[maybe_unused]] const std::uint64_t stream_id, [[maybe_unused]] const char* op_name,
                                 [[maybe_unused]] const QuicStreamError& err) {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
    if (logging::level_enabled(spdlog::level::trace)) {
        if (err.code() == QuicStreamErrorCode::STREAM_RESET && err.app_error_code()) {
            SPDLOG_TRACE("QUIC stream {} {} aborted by peer with error code 0x{:x}: {}", stream_id, op_name,
                         *err.app_error_code(), detail::ssl_errors());
        } else {
            SPDLOG_TRACE("QUIC stream {} {} failed with {}: {}", stream_id, op_name, stream_error_code_name(err.code()),
                         detail::ssl_errors());
        }
    } else {
        ERR_clear_error();
    }
#else
    ERR_clear_error();
#endif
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

OpenSslQuicStream::OpenSslQuicStream(OpenSslQuicConnection& connection, detail::SslPtr stream, const std::uint64_t id,
                                     const QuicStreamType type, const bool is_local) noexcept
    : conn_(connection), stream_(std::move(stream)), id_(id), type_(type) {
    conn_.on_stream_constructed();
    if (stream_) {
        SSL_set_mode(stream_.get(), SSL_MODE_ENABLE_PARTIAL_WRITE);
        partial_write_enabled_ = (SSL_get_mode(stream_.get()) & SSL_MODE_ENABLE_PARTIAL_WRITE) != 0;
    }
    if (type_ == QuicStreamType::UNI) {
        if (is_local) {
            read_side_ = ReadSide::DISABLED;
        } else {
            write_side_ = WriteSide::DISABLED;
        }
    }
}

OpenSslQuicStream::~OpenSslQuicStream() noexcept {
    assert(!read_in_progress_ && !write_in_progress_ &&
           "QuicStream destroyed while a stream operation is still in progress");
    if (read_in_progress_ || write_in_progress_) {
        std::terminate();
    }
    close();
    conn_.on_stream_destroyed();
}

bool OpenSslQuicStream::both_sides_finished() const noexcept {
    const bool read_done = read_side_ == ReadSide::REMOTE_FIN || read_side_ == ReadSide::DISABLED;
    const bool write_done = write_side_ == WriteSide::LOCAL_FIN || write_side_ == WriteSide::DISABLED;
    return read_done && write_done;
}

bool OpenSslQuicStream::both_sides_terminated() const noexcept {
    return read_side_ != ReadSide::OPEN && write_side_ != WriteSide::OPEN;
}

QuicStreamError OpenSslQuicStream::make_connection_failed_error() const noexcept {
    if (conn_app_error_.has_value()) {
        return QuicStreamError::connection_failed(conn_app_error_, id_);
    }
    return conn_.connection_failed_error(id_);
}

void OpenSslQuicStream::maybe_release_terminal_stream(const bool allow_release) noexcept {
    if (!allow_release || !both_sides_terminated()) {
        return;
    }
    if (stream_) {
        stream_.reset();
    }
    detach_from_connection();
}

void OpenSslQuicStream::detach_from_connection() noexcept {
    if (registered_) {
        registered_ = false;
        conn_.unregister_stream(id_, this);
    }
    if (counted_as_stale_failed_) {
        counted_as_stale_failed_ = false;
        conn_.release_stale_failed_stream();
    }
}

void OpenSslQuicStream::on_connection_failed(const std::optional<std::uint64_t> app_error_code) noexcept {
    if (local_closed_ || local_reset_ || both_sides_terminated()) {
        return;
    }
    conn_failed_ = true;
    if (app_error_code.has_value() && !conn_app_error_.has_value()) {
        conn_app_error_ = app_error_code;
    }
}

void OpenSslQuicStream::on_connection_teardown(const std::optional<std::uint64_t> app_error_code,
                                               const bool mark_stale_failed) noexcept {
    on_connection_failed(app_error_code);
    // Free stream SSL before the parent connection frees its SSL handle.
    stream_.reset();
    registered_ = false;
    if (mark_stale_failed && !local_closed_ && !local_reset_ && !both_sides_terminated()) {
        counted_as_stale_failed_ = true;
    }
}

QuicStreamState OpenSslQuicStream::state() const noexcept {
    if (local_closed_ || both_sides_finished()) {
        return QuicStreamState::CLOSED;
    }
    if (local_reset_ || read_side_ == ReadSide::RESET_REMOTE || write_side_ == WriteSide::RESET_REMOTE) {
        return QuicStreamState::RESET;
    }
    if (conn_failed_ || !conn_.connected()) {
        return QuicStreamState::FAILED;
    }
    if (type_ == QuicStreamType::BIDI) {
        if (write_side_ == WriteSide::LOCAL_FIN && read_side_ == ReadSide::OPEN) {
            return QuicStreamState::HALF_CLOSED_LOCAL;
        }
        if (read_side_ == ReadSide::REMOTE_FIN && write_side_ == WriteSide::OPEN) {
            return QuicStreamState::HALF_CLOSED_REMOTE;
        }
    }
    return QuicStreamState::OPEN;
}

bool OpenSslQuicStream::connected() const noexcept {
    const QuicStreamState current = state();
    return (current == QuicStreamState::OPEN || current == QuicStreamState::HALF_CLOSED_LOCAL ||
            current == QuicStreamState::HALF_CLOSED_REMOTE) &&
           conn_.connected();
}

std::optional<QuicStreamError> OpenSslQuicStream::check_active_stream_state() noexcept {
    if (local_closed_) {
        return QuicStreamError::closed(id_);
    }
    if (local_reset_) {
        return QuicStreamError::stream_reset(local_reset_code_, id_);
    }
    if (conn_failed_ || !conn_.check_connected() || !stream_) {
        return make_connection_failed_error();
    }
    return std::nullopt;
}

coro::Task<std::expected<std::size_t, QuicStreamError>> OpenSslQuicStream::read_some(
    const std::span<std::uint8_t> buffer) {
    co_await coro::checkpoint();
    if (read_in_progress_ || !can_read()) {
        co_return std::unexpected(QuicStreamError::invalid_state(id_));
    }
    if (local_closed_) {
        co_return std::unexpected(QuicStreamError::closed(id_));
    }
    if (local_reset_) {
        co_return std::unexpected(QuicStreamError::stream_reset(local_reset_code_, id_));
    }
    if (read_side_ == ReadSide::RESET_REMOTE) {
        co_return std::unexpected(QuicStreamError::stream_reset(read_reset_code_, id_));
    }
    if (read_side_ == ReadSide::REMOTE_FIN) {
        co_return std::unexpected(QuicStreamError::end_of_stream(id_));
    }
    if (conn_failed_ || !conn_.check_connected() || !stream_) {
        co_return std::unexpected(make_connection_failed_error());
    }
    if (buffer.empty()) {
        co_return std::size_t{0};
    }

    const BoolFlagGuard read_guard{read_in_progress_};
    const OpenSslQuicConnection::ActiveOpGuard op_guard{conn_};

    for (;;) {
        co_await coro::checkpoint();
        if (const auto err = check_active_stream_state()) {
            co_return std::unexpected(*err);
        }

        ERR_clear_error();
        std::size_t read_bytes = 0;
        const int ok = SSL_read_ex(stream_.get(), buffer.data(), buffer.size(), &read_bytes);
        if (ok == 1 && read_bytes > 0) {
#ifdef SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT
            if (conn_.raw_conn() != nullptr && SSL_net_write_desired(conn_.raw_conn()) != 0) {
                conn_.drive_events();
            }
#else
            conn_.wake_io();
#endif
            co_return read_bytes;
        }

        switch (detail::classify_ssl_error(SSL_get_error(stream_.get(), ok))) {
            case detail::SslWaitAction::END_OF_STREAM:
                read_side_ = ReadSide::REMOTE_FIN;
                maybe_release_terminal_stream(!write_in_progress_);
                conn_.drive_events();
                co_return std::unexpected(QuicStreamError::end_of_stream(id_));
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                if (auto waited = co_await conn_.wait_for_io(); !waited) {
                    if (local_closed_) {
                        co_return std::unexpected(QuicStreamError::closed(id_));
                    }
                    if (local_reset_) {
                        co_return std::unexpected(QuicStreamError::stream_reset(local_reset_code_, id_));
                    }
                    const QuicStreamError err = make_connection_failed_error();
                    conn_.fail_connection();
                    co_return std::unexpected(err);
                }
                break;
            case detail::SslWaitAction::FAILED: {
                const QuicStreamError err =
                    quic::classify_stream_failure(conn_.raw_conn(), stream_.get(), quic::StreamDirection::READ, id_);
                clear_or_trace_stream_error(id_, "read", err);
                if (err.code() == QuicStreamErrorCode::CONNECTION_FAILED) {
                    on_connection_failed(err.app_error_code());
                    conn_.fail_connection();
                } else if (err.code() == QuicStreamErrorCode::STREAM_RESET) {
                    read_side_ = ReadSide::RESET_REMOTE;
                    read_reset_code_ = err.app_error_code();
                    maybe_release_terminal_stream(!write_in_progress_);
                }
                co_return std::unexpected(err);
            }
        }
    }
}

std::optional<QuicStreamError> OpenSslQuicStream::check_write_preconditions(
    const bool allow_already_finished) noexcept {
    if (write_in_progress_ || !can_write()) {
        return QuicStreamError::invalid_state(id_);
    }
    if (local_closed_) {
        return QuicStreamError::closed(id_);
    }
    if (local_reset_) {
        return QuicStreamError::stream_reset(local_reset_code_, id_);
    }
    if (write_side_ == WriteSide::RESET_REMOTE) {
        return QuicStreamError::stream_reset(write_reset_code_, id_);
    }
    if (write_side_ == WriteSide::LOCAL_FIN && !allow_already_finished) {
        return QuicStreamError::closed(id_);
    }
    if (write_side_ != WriteSide::LOCAL_FIN && (conn_failed_ || !conn_.check_connected() || !stream_)) {
        return make_connection_failed_error();
    }
    return std::nullopt;
}

QuicStreamError OpenSslQuicStream::handle_write_wait_failure() noexcept {
    if (local_closed_) {
        return QuicStreamError::closed(id_);
    }
    if (local_reset_) {
        return QuicStreamError::stream_reset(local_reset_code_, id_);
    }
    const QuicStreamError err = make_connection_failed_error();
    conn_.fail_connection();
    return err;
}

void OpenSslQuicStream::complete_local_fin() noexcept {
    write_side_ = WriteSide::LOCAL_FIN;
    maybe_release_terminal_stream(!read_in_progress_);
    conn_.drive_events();
}

std::optional<QuicStreamError> OpenSslQuicStream::handle_write_terminal_error(
    const char* op_name, const bool concluding, const bool allow_already_finished) noexcept {
    const QuicStreamError err =
        concluding ? quic::classify_conclude_failure(conn_.raw_conn(), stream_.get(), id_)
                   : quic::classify_stream_failure(conn_.raw_conn(), stream_.get(), quic::StreamDirection::WRITE, id_);
    clear_or_trace_stream_error(id_, op_name, err);
    if (allow_already_finished && err.code() == QuicStreamErrorCode::CLOSED &&
        SSL_get_stream_write_state(stream_.get()) == SSL_STREAM_STATE_FINISHED) {
        return std::nullopt;
    }
    if (err.code() == QuicStreamErrorCode::CONNECTION_FAILED) {
        on_connection_failed(err.app_error_code());
        conn_.fail_connection();
    } else if (err.code() == QuicStreamErrorCode::STREAM_RESET) {
        write_side_ = WriteSide::RESET_REMOTE;
        write_reset_code_ = err.app_error_code();
        maybe_release_terminal_stream(!read_in_progress_);
    }
    return err;
}

OpenSslQuicStream::WriteAttemptResult OpenSslQuicStream::attempt_write(const std::span<const std::uint8_t> data,
                                                                       [[maybe_unused]] const bool conclude,
                                                                       CancelledWriteGuard& retry_guard) noexcept {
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
        SPDLOG_TRACE("QUIC stream {} write made no progress with {} bytes remaining; retrying after I/O", id_,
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
    if (partial_write_enabled_ || !stream_ || local_closed_ || local_reset_ || !conn_.check_connected()) {
        return;
    }
    const std::uint64_t cancel_code = conn_.app_errors().stream_cancel;
    quic::reset_stream_send_side(stream_.get(), cancel_code);
    local_reset_ = true;
    local_reset_code_ = cancel_code;
    stream_.reset();
    detach_from_connection();
    conn_.drive_events();
}

coro::Task<std::expected<std::size_t, QuicStreamError>> OpenSslQuicStream::send_some(
    const std::span<const std::uint8_t> data) {
    co_await coro::checkpoint();
    if (const auto err = check_write_preconditions(/*allow_already_finished=*/false)) {
        co_return std::unexpected(*err);
    }
    if (data.empty()) {
        co_return std::size_t{0};
    }

    const BoolFlagGuard write_guard{write_in_progress_};
    const OpenSslQuicConnection::ActiveOpGuard op_guard{conn_};
    CancelledWriteGuard retry_guard{*this};

    for (;;) {
        co_await coro::checkpoint();
        if (const auto err = check_active_stream_state()) {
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
            co_return std::unexpected(handle_write_wait_failure());
        }
    }
}

coro::Task<std::expected<void, QuicStreamError>> OpenSslQuicStream::send_all_and_finish(
    [[maybe_unused]] const std::span<const std::uint8_t> data) {
#ifdef SSL_WRITE_FLAG_CONCLUDE
    co_await coro::checkpoint();
    if (const auto err = check_write_preconditions(/*allow_already_finished=*/data.empty())) {
        co_return std::unexpected(*err);
    }
    if (data.empty()) {
        co_return co_await finish();
    }

    const BoolFlagGuard write_guard{write_in_progress_};
    const OpenSslQuicConnection::ActiveOpGuard op_guard{conn_};
    CancelledWriteGuard retry_guard{*this};
    std::span<const std::uint8_t> remaining = data;

    for (;;) {
        co_await coro::checkpoint();
        if (const auto err = check_active_stream_state()) {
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
            remaining = remaining.subspan(step.written);
            continue;
        }
        if (step.status == WriteAttemptStatus::FAILED) {
            co_return std::unexpected(*step.error);
        }
        if (auto waited = co_await conn_.wait_for_io(); !waited) {
            retry_guard.set_retry_pending(false);
            co_return std::unexpected(handle_write_wait_failure());
        }
    }
#else
    co_return co_await QuicStream::send_all_and_finish(data);
#endif
}

coro::Task<std::expected<void, QuicStreamError>> OpenSslQuicStream::finish() {
    co_await coro::checkpoint();
    if (const auto err = check_write_preconditions(/*allow_already_finished=*/true)) {
        co_return std::unexpected(*err);
    }
    if (write_side_ == WriteSide::LOCAL_FIN) {
        co_return {};
    }

    const BoolFlagGuard write_guard{write_in_progress_};
    const OpenSslQuicConnection::ActiveOpGuard op_guard{conn_};

    for (;;) {
        co_await coro::checkpoint();
        if (const auto err = check_active_stream_state()) {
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
                    co_return std::unexpected(handle_write_wait_failure());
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
    if (app_error_code > MAX_QUIC_APP_ERROR_CODE) {
        co_return std::unexpected(QuicStreamError::invalid_state(id_));
    }
    if (local_closed_ || both_sides_finished()) {
        co_return std::unexpected(QuicStreamError::closed(id_));
    }
    if (local_reset_) {
        co_return std::unexpected(QuicStreamError::stream_reset(local_reset_code_, id_));
    }
    if (write_side_ == WriteSide::RESET_REMOTE) {
        co_return std::unexpected(QuicStreamError::stream_reset(write_reset_code_, id_));
    }
    if (write_side_ != WriteSide::OPEN) {
        co_return std::unexpected(QuicStreamError::invalid_state(id_));
    }
    if (conn_failed_ || !conn_.check_connected() || !stream_) {
        co_return std::unexpected(make_connection_failed_error());
    }

    ERR_clear_error();
    const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = app_error_code};
    if (SSL_stream_reset(stream_.get(), &reset_args, sizeof(reset_args)) != 1) {
        const QuicStreamError err =
            quic::classify_stream_failure(conn_.raw_conn(), stream_.get(), quic::StreamDirection::WRITE, id_);
        clear_or_trace_stream_error(id_, "reset", err);
        if (err.code() == QuicStreamErrorCode::CONNECTION_FAILED) {
            on_connection_failed(err.app_error_code());
            conn_.fail_connection();
        } else if (err.code() == QuicStreamErrorCode::STREAM_RESET) {
            write_side_ = WriteSide::RESET_REMOTE;
            write_reset_code_ = err.app_error_code();
            maybe_release_terminal_stream(!read_in_progress_ && !write_in_progress_);
        }
        co_return std::unexpected(err);
    }

    local_reset_ = true;
    local_reset_code_ = app_error_code;
    stream_.reset();
    detach_from_connection();
    conn_.drive_events();
    co_return {};
}

void OpenSslQuicStream::close() noexcept {
    if (local_closed_) {
        detach_from_connection();
        return;
    }
    local_closed_ = true;
    if (stream_) {
        if (write_side_ == WriteSide::OPEN && conn_.connected()) {
            quic::reset_stream_send_side(stream_.get(), conn_.app_errors().stream_cancel);
        }
        stream_.reset();
        conn_.drive_events();
    } else if (read_in_progress_ || write_in_progress_) {
        conn_.wake_io();
    }
    detach_from_connection();
}

}  // namespace net
