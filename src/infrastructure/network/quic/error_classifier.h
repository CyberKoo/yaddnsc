//
// net — pure OpenSSL QUIC connection/stream error classification.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_ERROR_CLASSIFIER_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_ERROR_CLASSIFIER_H

#include <cstdint>
#include <optional>

#include "infrastructure/network/transport/quic_connection.h"

#include "config_cmake.h"

struct ssl_st;

namespace net::quic {

#if YADDNSC_HAS_QUIC

enum class StreamDirection { READ, WRITE };

struct StreamFailureClassification {
    QuicStreamError error{QuicStreamError::connection_failed()};
    bool send_side_open{false};
};

/// Return true if the QUIC connection has terminated. When the peer closed it
/// with an application-level CONNECTION_CLOSE frame, populate @p app_error_code.
[[nodiscard]] bool query_conn_closed(ssl_st* conn, std::optional<std::uint64_t>& app_error_code) noexcept;

/// Distinguish a peer-initiated single-stream reset (RESET_STREAM / STOP_SENDING)
/// from a connection-level failure so healthy sibling streams stay alive.
[[nodiscard]] StreamFailureClassification classify_stream_failure(ssl_st* conn, ssl_st* stream,
                                                                  StreamDirection dir) noexcept;

/// Return true if SSL_new_stream failed purely due to peer stream count limits.
[[nodiscard]] bool is_stream_count_limited(bool conn_closed, unsigned long ssl_err) noexcept;

/// Reset the send side of a QUIC stream and clear any residual OpenSSL error.
void reset_stream_send_side(ssl_st* stream, std::uint64_t error_code) noexcept;

#endif  // YADDNSC_HAS_QUIC

}  // namespace net::quic

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_ERROR_CLASSIFIER_H
