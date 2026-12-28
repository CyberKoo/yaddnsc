//
// net — construction-time options for QUIC connections.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_OPTIONS_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_OPTIONS_H

#include <cstdint>

namespace net {

/// Outbound QUIC application error codes supplied by the application protocol
/// layer (e.g. RFC 9250 §4.3 DoQ codes injected by DoqResolver).
struct QuicAppErrorCodes {
    /// Application error code sent on graceful CONNECTION_CLOSE.
    std::uint64_t graceful_close{0};
    /// Application error code sent on send-side RESET_STREAM before FIN.
    /// Note: OpenSSL 3.2–3.5 exposes no public API to set a non-zero error code
    /// on outbound STOP_SENDING frames after send-side FIN; freeing the stream
    /// sends STOP_SENDING(0).
    std::uint64_t stream_cancel{0};
};

/// Policy for peer-initiated QUIC streams on a client connection.
enum class QuicIncomingStreamPolicy {
    REJECT,  ///< Reject peer-initiated streams with `incoming_stream_reject_code`.
    ACCEPT,  ///< Queue peer-initiated streams for `QuicConnection::accept_stream()`.
};

/// Protocol-level configuration for a QUIC connection.
struct QuicOptions {
    /// Application error codes used for graceful close and stream cancellation.
    QuicAppErrorCodes app_errors{};

    /// Whether peer-initiated streams are accepted or rejected.
    QuicIncomingStreamPolicy incoming_streams{QuicIncomingStreamPolicy::REJECT};

    /// Application error code sent when rejecting peer-initiated streams.
    std::uint64_t incoming_stream_reject_code{0};
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_OPTIONS_H
