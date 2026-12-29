//
// net — best-effort OpenSSL QUIC diagnostic error-queue logging helpers.
//

#include "ssl_error_log.h"

#include <cstdint>
#include <string_view>

#include <openssl/err.h>
#include <spdlog/spdlog.h>

#include "infrastructure/network/transport/quic_stream.h"
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/tls/openssl_error.hpp"
#endif

namespace net::quic::detail {
namespace {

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

}  // namespace

void clear_or_debug_ssl_error([[maybe_unused]] const char* label) noexcept {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
    try {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("{} failed: {}", label, net::detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
    } catch (...) {
        ERR_clear_error();
    }
#else
    ERR_clear_error();
#endif
}

void clear_or_debug_handshake_error([[maybe_unused]] const std::string_view peer_label) noexcept {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
    try {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG(R"(QUIC handshake failed for "{}": {})", peer_label, net::detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
    } catch (...) {
        ERR_clear_error();
    }
#else
    ERR_clear_error();
#endif
}

void clear_or_trace_ssl_error([[maybe_unused]] const char* label) noexcept {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
    try {
        if (logging::level_enabled(spdlog::level::trace)) {
            SPDLOG_TRACE("{} failed: {}", label, net::detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
    } catch (...) {
        ERR_clear_error();
    }
#else
    ERR_clear_error();
#endif
}

void clear_or_trace_stream_error([[maybe_unused]] const std::uint64_t stream_id, [[maybe_unused]] const char* op_name,
                                 [[maybe_unused]] const QuicStreamError& err) noexcept {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
    try {
        if (logging::level_enabled(spdlog::level::trace)) {
            if (err.code() == QuicStreamErrorCode::STREAM_RESET && err.app_error_code()) {
                SPDLOG_TRACE("QUIC stream {} {} aborted by peer with error code 0x{:x}: {}", stream_id, op_name,
                             *err.app_error_code(), net::detail::ssl_errors());
            } else {
                SPDLOG_TRACE("QUIC stream {} {} failed with {}: {}", stream_id, op_name,
                             stream_error_code_name(err.code()), net::detail::ssl_errors());
            }
        } else {
            ERR_clear_error();
        }
    } catch (...) {
        ERR_clear_error();
    }
#else
    ERR_clear_error();
#endif
}

}  // namespace net::quic::detail
