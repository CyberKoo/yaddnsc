//
// net — pure OpenSSL QUIC connection/stream error classification implementation.
//

#include "error_classifier.h"

#include <cstdint>
#include <optional>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/sslerr.h>

namespace net::quic {
namespace {

using GetStreamErrFn = int (*)(SSL*, std::uint64_t*);

[[nodiscard]] std::optional<QuicStreamError> classify_side_state(ssl_st* stream, const int side_state,
                                                                 const StreamDirection dir,
                                                                 const std::optional<std::uint64_t> conn_app_code,
                                                                 const std::optional<std::uint64_t> stream_id,
                                                                 const GetStreamErrFn get_err) noexcept {
    switch (side_state) {
        case SSL_STREAM_STATE_CONN_CLOSED:
            return QuicStreamError::connection_failed(conn_app_code, stream_id);
        case SSL_STREAM_STATE_RESET_REMOTE: {
            std::uint64_t app_code = 0;
            if (get_err(stream, &app_code) == 1) {
                return QuicStreamError::stream_reset(app_code, stream_id);
            }
            return QuicStreamError::stream_reset(std::nullopt, stream_id);
        }
        case SSL_STREAM_STATE_RESET_LOCAL:
            return QuicStreamError::stream_reset(std::nullopt, stream_id);
        case SSL_STREAM_STATE_FINISHED:
            if (dir == StreamDirection::WRITE) {
                return QuicStreamError::closed(stream_id);
            }
            // On the read side, SSL_STREAM_STATE_FINISHED may be reported while
            // unread bytes still sit in OpenSSL's receive buffer; only
            // SSL_ERROR_ZERO_RETURN from SSL_read_ex proves all data before FIN
            // has been delivered.
            return std::nullopt;
        case SSL_STREAM_STATE_WRONG_DIR:
            return QuicStreamError::invalid_state(stream_id);
        default:
            return std::nullopt;
    }
}

}  // namespace

bool query_conn_closed(ssl_st* conn, std::optional<std::uint64_t>& app_error_code) noexcept {
    app_error_code.reset();
    if (conn == nullptr) {
        return true;
    }
    SSL_CONN_CLOSE_INFO close_info{};
    if (SSL_get_conn_close_info(conn, &close_info, sizeof(close_info)) != 1) {
        return false;
    }
    constexpr std::uint32_t NON_PEER_APP_FLAGS = SSL_CONN_CLOSE_FLAG_TRANSPORT | SSL_CONN_CLOSE_FLAG_LOCAL;
    if ((close_info.flags & NON_PEER_APP_FLAGS) == 0U) {
        app_error_code = close_info.error_code;
    }
    return true;
}

QuicStreamError classify_stream_failure(ssl_st* conn, ssl_st* stream, const StreamDirection dir,
                                        const std::optional<std::uint64_t> stream_id) noexcept {
    std::optional<std::uint64_t> conn_app_code;
    if (query_conn_closed(conn, conn_app_code)) {
        return QuicStreamError::connection_failed(conn_app_code, stream_id);
    }
    if (stream == nullptr) {
        return QuicStreamError::connection_failed(conn_app_code, stream_id);
    }

    if (dir == StreamDirection::READ) {
        // Only query the receive side: after send-side FIN, OpenSSL's
        // SSL_get_stream_write_state() can dereference retired send state.
        const int read_state = SSL_get_stream_read_state(stream);
        if (const auto err = classify_side_state(stream, read_state, StreamDirection::READ, conn_app_code, stream_id,
                                                 &SSL_get_stream_read_error_code)) {
            return *err;
        }
        return QuicStreamError::connection_failed(std::nullopt, stream_id);
    }

    const int write_state = SSL_get_stream_write_state(stream);
    if (const auto err = classify_side_state(stream, write_state, StreamDirection::WRITE, conn_app_code, stream_id,
                                             &SSL_get_stream_write_error_code)) {
        return *err;
    }

    return QuicStreamError::connection_failed(std::nullopt, stream_id);
}

QuicStreamError classify_conclude_failure(ssl_st* conn, ssl_st* stream,
                                          const std::optional<std::uint64_t> stream_id) noexcept {
    return classify_stream_failure(conn, stream, StreamDirection::WRITE, stream_id);
}

bool is_stream_count_limited([[maybe_unused]] ssl_st* conn, const bool conn_closed,
                             [[maybe_unused]] const unsigned long ssl_err, [[maybe_unused]] const bool uni) noexcept {
    if (conn_closed) {
        return false;
    }
#ifdef SSL_R_STREAM_COUNT_LIMITED
    if (ERR_GET_LIB(ssl_err) == ERR_LIB_SSL && ERR_GET_REASON(ssl_err) == SSL_R_STREAM_COUNT_LIMITED) {
        return true;
    }
#endif
#if defined(SSL_VALUE_QUIC_STREAM_BIDI_LOCAL_AVAIL) && defined(SSL_VALUE_QUIC_STREAM_UNI_LOCAL_AVAIL)
    if (ssl_err == 0 && conn != nullptr) {
        std::uint64_t avail = 0;
        const int ok = uni ? SSL_get_quic_stream_uni_local_avail(conn, &avail)
                           : SSL_get_quic_stream_bidi_local_avail(conn, &avail);
        if (ok == 1 && avail == 0) {
            return true;
        }
    }
#endif
    return false;
}

std::optional<QuicStreamError> classify_accept_stream_failure(ssl_st* conn, const unsigned long ssl_err) noexcept {
    std::optional<std::uint64_t> conn_app_code;
    if (query_conn_closed(conn, conn_app_code)) {
        return QuicStreamError::connection_failed(conn_app_code);
    }
    if (ssl_err == 0) {
        // Non-blocking SSL_accept_stream returns NULL with an empty error queue
        // when no peer-initiated stream is currently available.
        return std::nullopt;
    }
    return QuicStreamError::connection_failed(conn_app_code);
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

}  // namespace net::quic
