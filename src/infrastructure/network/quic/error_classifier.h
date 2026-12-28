//
// net — pure OpenSSL QUIC connection/stream error classification.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_ERROR_CLASSIFIER_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_ERROR_CLASSIFIER_H

#include <cstdint>
#include <optional>

#include "infrastructure/network/transport/quic_stream.h"

#include "config_cmake.h"

struct ssl_st;

namespace net::quic {

#if YADDNSC_HAS_QUIC

enum class StreamDirection { READ, WRITE };

/// Return true if the QUIC connection has terminated. When the peer closed it
/// with an application-level CONNECTION_CLOSE frame, populate @p app_error_code.
[[nodiscard]] bool query_conn_closed(ssl_st* conn, std::optional<std::uint64_t>& app_error_code) noexcept;

/// Distinguish a peer-initiated single-stream reset (RESET_STREAM / STOP_SENDING)
/// or stream-state error from a connection-level failure so healthy sibling
/// streams stay alive. Evaluates only the requested @p dir so receive-side and
/// send-side resets remain independent.
[[nodiscard]] QuicStreamError classify_stream_failure(ssl_st* conn, ssl_st* stream, StreamDirection dir,
                                                      std::optional<std::uint64_t> stream_id = std::nullopt) noexcept;

/// Classify a failure from SSL_stream_conclude() or SSL_write_ex2(..., SSL_WRITE_FLAG_CONCLUDE).
[[nodiscard]] QuicStreamError classify_conclude_failure(ssl_st* conn, ssl_st* stream,
                                                        std::optional<std::uint64_t> stream_id = std::nullopt) noexcept;

/// Return true if SSL_new_stream failed purely due to peer stream count limits.
[[nodiscard]] bool is_stream_count_limited(ssl_st* conn, bool conn_closed, unsigned long ssl_err,
                                           bool uni = false) noexcept;

/// Classify a NULL return from SSL_accept_stream(conn, NO_BLOCK).
/// Returns std::nullopt when no incoming stream is queued yet and the caller
/// should wait for more I/O events.
[[nodiscard]] std::optional<QuicStreamError> classify_accept_stream_failure(ssl_st* conn,
                                                                            unsigned long ssl_err) noexcept;

/// Reset the send side of a QUIC stream and clear any residual OpenSSL error.
void reset_stream_send_side(ssl_st* stream, std::uint64_t error_code) noexcept;

#endif  // YADDNSC_HAS_QUIC

}  // namespace net::quic

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_ERROR_CLASSIFIER_H
