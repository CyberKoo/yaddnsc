//
// net — pure OpenSSL QUIC connection/stream error classification implementation.
//

#include "error_classifier.h"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/sslerr.h>

namespace net::quic {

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

StreamFailureClassification classify_stream_failure(ssl_st* conn, ssl_st* stream, const StreamDirection dir) noexcept {
    std::optional<std::uint64_t> conn_app_code;
    if (query_conn_closed(conn, conn_app_code)) {
        return {.error = QuicStreamError::connection_failed(conn_app_code)};
    }

    if (dir == StreamDirection::READ) {
        // Only query the receive side after send-side FIN: OpenSSL's
        // SSL_get_stream_write_state() can dereference retired send state.
        const int read_state = SSL_get_stream_read_state(stream);
        if (read_state == SSL_STREAM_STATE_CONN_CLOSED) {
            return {.error = QuicStreamError::connection_failed(conn_app_code)};
        }
        if (read_state == SSL_STREAM_STATE_RESET_REMOTE) {
            std::uint64_t app_code = 0;
            if (SSL_get_stream_read_error_code(stream, &app_code) == 1) {
                return {.error = QuicStreamError::stream_reset(app_code)};
            }
            return {.error = QuicStreamError::stream_reset()};
        }
        return {.error = QuicStreamError::connection_failed()};
    }

    const int write_state = SSL_get_stream_write_state(stream);
    if (write_state == SSL_STREAM_STATE_CONN_CLOSED) {
        return {.error = QuicStreamError::connection_failed(conn_app_code)};
    }
    if (write_state == SSL_STREAM_STATE_RESET_REMOTE) {
        std::uint64_t app_code = 0;
        if (SSL_get_stream_write_error_code(stream, &app_code) == 1) {
            return {.error = QuicStreamError::stream_reset(app_code)};
        }
        return {.error = QuicStreamError::stream_reset()};
    }

    const int read_state = SSL_get_stream_read_state(stream);
    if (read_state == SSL_STREAM_STATE_CONN_CLOSED) {
        return {.error = QuicStreamError::connection_failed(conn_app_code)};
    }
    if (read_state == SSL_STREAM_STATE_RESET_REMOTE) {
        std::uint64_t app_code = 0;
        if (SSL_get_stream_read_error_code(stream, &app_code) == 1) {
            return {.error = QuicStreamError::stream_reset(app_code),
                    .send_side_open = write_state == SSL_STREAM_STATE_OK};
        }
        return {.error = QuicStreamError::stream_reset(), .send_side_open = write_state == SSL_STREAM_STATE_OK};
    }

    return {.error = QuicStreamError::connection_failed()};
}

bool is_stream_count_limited(const bool conn_closed, [[maybe_unused]] const unsigned long ssl_err) noexcept {
#ifdef SSL_R_STREAM_COUNT_LIMITED
    return !conn_closed && ERR_GET_LIB(ssl_err) == ERR_LIB_SSL && ERR_GET_REASON(ssl_err) == SSL_R_STREAM_COUNT_LIMITED;
#else
    return false;
#endif
}

void reset_stream_send_side(ssl_st* stream, const std::uint64_t error_code) noexcept {
    const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = error_code};
    if (SSL_stream_reset(stream, &reset_args, sizeof(reset_args)) != 1) {
        ERR_clear_error();
    }
}

}  // namespace net::quic
