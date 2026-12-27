//
// net — OpenSslQuicConnection single-stream request/response exchange.
//

#include <array>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include "coro/cancelled.h"
#include "coro/checkpoint.hpp"
#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/tls/detail/ssl_util.h"
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/tls/openssl_error.hpp"
#endif

#include "connection.h"

namespace net {
namespace {

/// Write a slice of a QUIC request stream (with combined FIN on OpenSSL >= 3.3).
[[nodiscard]] int write_stream_slice(SSL* stream, std::span<const std::uint8_t> remaining,
                                     std::size_t& written) noexcept {
#ifdef SSL_WRITE_FLAG_CONCLUDE
    return SSL_write_ex2(stream, remaining.data(), remaining.size(), SSL_WRITE_FLAG_CONCLUDE, &written);
#else
    return SSL_write_ex(stream, remaining.data(), remaining.size(), &written);
#endif
}

}  // namespace

std::expected<detail::SslPtr, QuicStreamError> OpenSslQuicConnection::open_stream() {
    // Process pending connection events (such as MAX_STREAMS) locally without
    // waking the active IoPump leader and all sibling streams on burst opens.
    if (conn_) {
        SSL_handle_events(conn_.get());
    }
    ERR_clear_error();
    detail::SslPtr stream{SSL_new_stream(conn_.get(), 0)};
    if (stream) {
        return stream;
    }

    const unsigned long ssl_err = ERR_peek_last_error();
    std::optional<std::uint64_t> conn_app_code;
    const bool conn_closed = quic::query_conn_closed(conn_.get(), conn_app_code);
    const bool stream_limited = quic::is_stream_count_limited(conn_closed, ssl_err);
    if (!stream_limited) {
        fail_connection();
    }
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
    if (logging::level_enabled(spdlog::level::trace)) {
        SPDLOG_TRACE("QUIC SSL_new_stream failed: {}", detail::ssl_errors());
    } else {
        ERR_clear_error();
    }
#else
    ERR_clear_error();
#endif
    if (stream_limited) {
        return std::unexpected(QuicStreamError::stream_limit());
    }
    return std::unexpected(QuicStreamError::connection_failed(conn_app_code));
}

QuicStreamError OpenSslQuicConnection::handle_write_failure(ssl_st* stream) {
    const auto classified = quic::classify_stream_failure(conn_.get(), stream, quic::StreamDirection::WRITE);
    const QuicStreamError err = classified.error;
    if (err.code() == QuicStreamErrorCode::CONNECTION_FAILED) {
        fail_connection();
    } else if (classified.send_side_open) {
        quic::reset_stream_send_side(stream, app_errors_.stream_cancel);
    }
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
    if (logging::level_enabled(spdlog::level::trace)) {
        if (err.code() == QuicStreamErrorCode::STREAM_RESET && err.app_error_code()) {
            SPDLOG_TRACE("QUIC stream write aborted by peer with error code 0x{:x}: {}", *err.app_error_code(),
                         detail::ssl_errors());
        } else {
            SPDLOG_TRACE("QUIC stream write failed: {}", detail::ssl_errors());
        }
    } else {
        ERR_clear_error();
    }
#else
    ERR_clear_error();
#endif
    return err;
}

coro::Task<std::expected<void, QuicStreamError>> OpenSslQuicConnection::write_request(
    ssl_st* stream, const std::span<const std::uint8_t> request) {
    auto remaining = request;
    for (;;) {
        if (!connected()) {
            co_return std::unexpected(connection_failed_error());
        }
#ifndef SSL_WRITE_FLAG_CONCLUDE
        if (remaining.empty()) {
            break;
        }
#endif
        ERR_clear_error();
        std::size_t written = 0;
        const int ok = write_stream_slice(stream, remaining, written);
        if (ok == 1) {
            if (written == remaining.size()) {
#ifdef SSL_WRITE_FLAG_CONCLUDE
                co_return {};
#else
                break;
#endif
            }
            if (written > 0) {
                remaining = remaining.subspan(written);
                continue;
            }
            SPDLOG_TRACE("QUIC stream write made no progress with {} bytes remaining", remaining.size());
            quic::reset_stream_send_side(stream, app_errors_.stream_cancel);
            co_return std::unexpected(QuicStreamError::stream_reset());
        }
        switch (detail::classify_ssl_error(SSL_get_error(stream, ok))) {
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                if (auto waited = co_await wait_for_io(); !waited) {
                    const QuicStreamError err = connection_failed_error();
                    fail_connection();
                    co_return std::unexpected(err);
                }
                break;
            case detail::SslWaitAction::END_OF_STREAM:
            case detail::SslWaitAction::FAILED:
                co_return std::unexpected(handle_write_failure(stream));
        }
    }

#ifndef SSL_WRITE_FLAG_CONCLUDE
    ERR_clear_error();
    if (SSL_stream_conclude(stream, 0) != 1) {
        co_return std::unexpected(handle_write_failure(stream));
    }
#endif
    co_return {};
}

coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> OpenSslQuicConnection::read_response(
    ssl_st* stream, const std::size_t max_response_bytes) {
    std::vector<std::uint8_t> response;
    for (;;) {
        if (!connected()) {
            co_return std::unexpected(connection_failed_error());
        }
        int ok = 0;
        {
            std::array<std::uint8_t, 4096> chunk;  // NOLINT(cppcoreguidelines-pro-type-member-init)
            ERR_clear_error();
            std::size_t read_bytes = 0;
            ok = SSL_read_ex(stream, chunk.data(), chunk.size(), &read_bytes);
            if (ok == 1 && read_bytes > 0) {
                assert(response.size() <= max_response_bytes);
                if (read_bytes > max_response_bytes - response.size()) {
                    SPDLOG_TRACE("QUIC stream response exceeded {} byte limit", max_response_bytes);
                    co_return std::unexpected(QuicStreamError::response_too_large());
                }
                const auto slice = std::span{chunk}.first(read_bytes);
                response.insert(response.end(), slice.begin(), slice.end());
                continue;
            }
        }
        switch (detail::classify_ssl_error(SSL_get_error(stream, ok))) {
            case detail::SslWaitAction::END_OF_STREAM:
                co_return response;
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                if (auto waited = co_await wait_for_io(); !waited) {
                    const QuicStreamError err = connection_failed_error();
                    fail_connection();
                    co_return std::unexpected(err);
                }
                break;
            case detail::SslWaitAction::FAILED: {
                const QuicStreamError err =
                    quic::classify_stream_failure(conn_.get(), stream, quic::StreamDirection::READ).error;
                if (err.code() == QuicStreamErrorCode::CONNECTION_FAILED) {
                    fail_connection();
                }
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
                if (logging::level_enabled(spdlog::level::trace)) {
                    if (err.code() == QuicStreamErrorCode::STREAM_RESET && err.app_error_code()) {
                        SPDLOG_TRACE("QUIC stream reset by peer with error code 0x{:x}: {}", *err.app_error_code(),
                                     detail::ssl_errors());
                    } else {
                        SPDLOG_TRACE("QUIC stream read failed: {}", detail::ssl_errors());
                    }
                } else {
                    ERR_clear_error();
                }
#else
                ERR_clear_error();
#endif
                co_return std::unexpected(err);
            }
        }
    }
}

coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> OpenSslQuicConnection::exchange_stream(
    const std::span<const std::uint8_t> request, const std::size_t max_response_bytes) {
    co_await coro::checkpoint();
    if (!connected()) {
        co_return std::unexpected(connection_failed_error());
    }

    const ActiveOpGuard active_guard{*this};
    detail::SslPtr stream;
    bool send_concluded = false;
    try {
        auto opened = open_stream();
        if (!opened) {
            co_return std::unexpected(opened.error());
        }
        stream = std::move(*opened);

        if (auto written = co_await write_request(stream.get(), request); !written) {
            stream.reset();
            if (written.error().code() != QuicStreamErrorCode::CONNECTION_FAILED) {
                drive_events();
            }
            co_return std::unexpected(written.error());
        }
        send_concluded = true;
        drive_events();

        auto response = co_await read_response(stream.get(), max_response_bytes);
        if (!response) {
            stream.reset();
            if (response.error().code() != QuicStreamErrorCode::CONNECTION_FAILED) {
                drive_events();
            }
            co_return std::unexpected(response.error());
        }
        stream.reset();
        co_return std::move(*response);
    } catch (const coro::Cancelled&) {
        if (stream && connected()) {
            if (!send_concluded) {
                quic::reset_stream_send_side(stream.get(), app_errors_.stream_cancel);
            }
            stream.reset();
            drive_events();
        } else {
            stream.reset();
        }
        throw;
    } catch (...) {
        ERR_clear_error();
        throw;
    }
}

}  // namespace net
