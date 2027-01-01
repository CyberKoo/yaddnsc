//
// http/detail — protocol-agnostic lost-connection retry and replay policy.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_RETRY_POLICY_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_RETRY_POLICY_H

#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/types.h"

namespace http::detail {

/// Failure from a single attempt on one PooledConnection.
struct ExchangeFailure {
    Error error;
    /// True when no request bytes were processed by the peer (e.g. a failed
    /// pre-send health probe, REFUSED_STREAM, or GOAWAY above last_stream_id).
    bool definitely_unprocessed{false};
};

/// Whether a lost connection may be recovered from by sending the request
/// again. An idempotent method (RFC 9110 §9.2.2) may always be replayed on a
/// rebuilt connection; an explicitly replay-safe request also when the peer
/// may already have processed it on a reused connection.
[[nodiscard]] bool may_replay(Method method, bool replay_safe, bool reused) noexcept;

/// Whether a failed exchange attempt should be retried once on a fresh
/// connection (`attempt == 0`, guaranteed unprocessed, or `CONNECTION_LOST`
/// permitted by `may_replay`).
[[nodiscard]] bool should_retry_exchange(const ExchangeFailure& failure, Method method, bool replay_safe, bool reused,
                                         int attempt) noexcept;

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_RETRY_POLICY_H
