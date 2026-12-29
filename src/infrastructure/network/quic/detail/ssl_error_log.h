//
// net — best-effort OpenSSL QUIC diagnostic error-queue logging helpers.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_SSL_ERROR_LOG_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_SSL_ERROR_LOG_H

#include <cstdint>
#include <string_view>

#include "config_cmake.h"

namespace net {

class QuicStreamError;

#if YADDNSC_HAS_QUIC
namespace quic::detail {

/// Log the OpenSSL error queue at DEBUG (under @p label) or clear it.
void clear_or_debug_ssl_error(const char* label) noexcept;

/// Log a QUIC handshake failure for @p peer_label at DEBUG or clear the queue.
void clear_or_debug_handshake_error(std::string_view peer_label) noexcept;

/// Log the OpenSSL error queue at TRACE (under @p label) or clear it.
void clear_or_trace_ssl_error(const char* label) noexcept;

/// Log a classified stream error at TRACE or clear the OpenSSL error queue.
void clear_or_trace_stream_error(std::uint64_t stream_id, const char* op_name, const QuicStreamError& err) noexcept;

}  // namespace quic::detail
#endif  // YADDNSC_HAS_QUIC

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_SSL_ERROR_LOG_H
