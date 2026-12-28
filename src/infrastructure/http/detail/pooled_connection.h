//
// http — protocol-agnostic connection slot owned by ConnectionPool.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOLED_CONNECTION_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOLED_CONNECTION_H

#include <cstddef>
#include <expected>

#include "coro/task.hpp"
#include "coro/time.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/exchange.h"
#include "infrastructure/http/types.h"

namespace http {
class ConnectionPool;

namespace protocol {
struct WireRequest;
}  // namespace protocol

namespace detail {

/// Failure from a single attempt on one PooledConnection.
struct ExchangeFailure {
    Error error;
    /// True when no request bytes were processed by the peer (e.g. a failed
    /// pre-send HTTP/1.x health probe, or HTTP/2 GOAWAY last_stream_id /
    /// RST_STREAM REFUSED_STREAM).
    bool definitely_unprocessed{false};
};

/// Connection slot managed by ConnectionPool.
///
/// HTTP/1.x connections serve one exchange at a time (`multiplexed() == false`)
/// and are checked out exclusively from the pool's idle list. Future HTTP/2
/// connections implement this interface with `multiplexed() == true` so
/// concurrent exchanges share one live entry without exclusive checkout.
class PooledConnection {
public:
    virtual ~PooledConnection() = default;

    PooledConnection(const PooledConnection&) = delete;
    PooledConnection& operator=(const PooledConnection&) = delete;
    PooledConnection(PooledConnection&&) = delete;
    PooledConnection& operator=(PooledConnection&&) = delete;

    /// True for multiplexed protocols (e.g. HTTP/2) that accept concurrent exchanges.
    [[nodiscard]] virtual bool multiplexed() const noexcept = 0;

    /// True while a new exchange may be started (not closed, broken, or draining).
    [[nodiscard]] virtual bool can_accept_exchange() const noexcept = 0;

    /// True when zero exchanges are in flight (eligible for LRU eviction or close).
    [[nodiscard]] virtual bool idle() const noexcept = 0;

    /// Number of in-flight exchanges currently bound to this connection.
    [[nodiscard]] virtual std::size_t active_exchanges() const noexcept = 0;

    /// True when past the peer keep-alive deadline or client-side idle deadline.
    [[nodiscard]] virtual bool expired(coro::TimePoint now) const noexcept = 0;

    /// Register one exchange lease before suspending on I/O.
    virtual void begin_exchange() noexcept = 0;

    /// Release one exchange lease on all exit paths, including cancellation.
    virtual void end_exchange() noexcept = 0;

    /// Run one validated request/response exchange on this connection.
    /// When `reused` is true, implementations verify connection health before
    /// sending bytes; a failed pre-send health probe drops the stale stream and
    /// sets `definitely_unprocessed = true` so `exchange_hop` dials a fresh
    /// connection once. Errors leave the connection non-reusable when framing
    /// or transport state may be tainted.
    [[nodiscard]] virtual coro::Task<std::expected<protocol::RawResponse, ExchangeFailure>> exchange(
        const protocol::WireRequest& wire, const Options& options, bool force_close, bool reused) = 0;

    /// Close the underlying transport immediately when idle, or defer teardown
    /// until active exchanges finish. Idempotent; never throws.
    virtual void close() noexcept = 0;

protected:
    PooledConnection() = default;
};

/// Run one validated request/response hop through `pool` (internal seam used
/// by `detail::exchange_redirects`). `force_close` is computed once by the
/// caller so the wire `Connection: close` header and pool retention cannot drift.
[[nodiscard]] coro::Task<std::expected<protocol::RawResponse, Error>> exchange_pooled_hop(
    ConnectionPool& pool, const Origin& origin, const protocol::WireRequest& wire, bool replay_safe, bool force_close,
    const Options& options);

}  // namespace detail
}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOLED_CONNECTION_H
