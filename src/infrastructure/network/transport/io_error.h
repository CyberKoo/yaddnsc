//
// net — error vocabulary for the coroutine transport layer.
//
// Recoverable transport failures use error values. Cancellation throws
// coro::Cancelled; deadlines are represented by the caller's ScopeOutcome.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_IO_ERROR_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_IO_ERROR_H

namespace net {

/// Failure vocabulary shared by every transport object.
enum class IoError {
    CONNECTION_FAILED,     ///< Unusable socket, connect/handshake failure, or a fatal I/O error.
    TLS_HANDSHAKE_FAILED,  ///< The TLS session was never established: unusable
                           ///< trust material or session setup, or a handshake
                           ///< or certificate-verification failure. Distinct
                           ///< from CONNECTION_FAILED so the layer above can
                           ///< tell a peer that would not complete a
                           ///< negotiation from an unreachable socket.
    RESPONSE_TOO_LARGE,    ///< The peer sent more bytes than the caller's
                           ///< framing/response budget allows. Distinct from
                           ///< CONNECTION_FAILED so callers fail fast instead
                           ///< of treating an oversized reply as a lost link.
    END_OF_STREAM,         ///< An orderly peer close ended the stream. Distinct
                           ///< from CONNECTION_FAILED so framing code can
                           ///< accept EOF only where the protocol allows it.
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_IO_ERROR_H
