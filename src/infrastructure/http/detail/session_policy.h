//
// http — keep-alive budget and idle-deadline policy for an HTTP/1.x connection.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_SESSION_POLICY_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_SESSION_POLICY_H

#include <chrono>
#include <optional>

#include "coro/time.h"
#include "infrastructure/http/protocol/types.h"

namespace http {

/// One HTTP/1.x connection's keep-alive budget and idle-deadline tracker.
///
/// The protocol layer reports what the peer did (ResponseFraming); this unit is
/// the only place that decides whether an HTTP/1.x connection survives an
/// exchange or has expired while idle.
///
/// Failure: none — every decision here is a predicate over framing facts and
/// the accumulated budget.
/// Thread safety: not thread-safe on its own; owned by H1Connection on the loop
/// thread (no locking required).
class SessionPolicy {
public:
    explicit SessionPolicy(std::chrono::seconds client_idle_timeout = std::chrono::seconds{0}) noexcept;

    /// Fold a response's keep-alive parameters into the budget and update both
    /// the peer keep-alive and client-side idle deadlines from `now`.
    void record(const ResponseFraming& framing, coro::TimePoint now) noexcept;

    /// Whether the connection may carry another request: the peer's framing
    /// permits it, the request did not ask to close, and the budget is not spent.
    [[nodiscard]] bool reusable(const ResponseFraming& framing, bool request_closes) const noexcept;

    /// Whether the effective idle deadline (earlier of peer and client) has passed at `now`.
    [[nodiscard]] bool expired(coro::TimePoint now) const noexcept;

    /// Effective idle deadline in loop time, if bounded by peer or client policy.
    [[nodiscard]] std::optional<coro::TimePoint> deadline() const noexcept;

    /// Forget the budget and active deadlines of a connection that is being dropped.
    void reset() noexcept;

private:
    std::chrono::seconds client_idle_timeout_{std::chrono::seconds{0}};
    /// Requests the peer still allows on this connection; absent when unbounded.
    std::optional<unsigned> remaining_;
    /// Idle window the peer granted; checked on reuse, never by a timer.
    std::optional<coro::TimePoint> peer_deadline_;
    /// Client-side idle lifetime cap applied after each completed exchange.
    std::optional<coro::TimePoint> client_deadline_;
};

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_SESSION_POLICY_H
