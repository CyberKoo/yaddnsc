//
// http — protocol-agnostic connection slot owned by ConnectionPool.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOLED_CONNECTION_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOLED_CONNECTION_H

#include <cstddef>
#include <expected>
#include <optional>
#include <utility>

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
    /// pre-send HTTP/1.x health probe).
    bool definitely_unprocessed{false};
};

/// Connection slot managed by ConnectionPool.
///
/// Each HTTP/1.x connection serves one exchange at a time and is checked out
/// exclusively from the pool's idle list via an RAII `Lease`.
class PooledConnection {
public:
    /// Move-only RAII lease keeping one exchange registered against this connection.
    class Lease {
    public:
        Lease() noexcept = default;

        Lease(Lease&& other) noexcept : owner_(std::exchange(other.owner_, nullptr)) {}

        Lease& operator=(Lease&& other) noexcept {
            if (this != &other) {
                [[maybe_unused]] const bool released = release();
                owner_ = std::exchange(other.owner_, nullptr);
            }
            return *this;
        }

        ~Lease() noexcept { [[maybe_unused]] const bool released = release(); }

        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        [[nodiscard]] explicit operator bool() const noexcept { return owner_ != nullptr; }

        [[nodiscard]] PooledConnection& connection() const noexcept { return *owner_; }

        /// Release this lease idempotently; returns true if this call released it.
        bool release() noexcept {
            if (owner_ == nullptr) {
                return false;
            }
            PooledConnection* conn = std::exchange(owner_, nullptr);
            conn->on_lease_released();
            return true;
        }

    private:
        friend class PooledConnection;

        explicit Lease(PooledConnection& owner) noexcept : owner_(&owner) {}

        PooledConnection* owner_{nullptr};
    };

    virtual ~PooledConnection() = default;

    PooledConnection(const PooledConnection&) = delete;
    PooledConnection& operator=(const PooledConnection&) = delete;
    PooledConnection(PooledConnection&&) = delete;
    PooledConnection& operator=(PooledConnection&&) = delete;

    /// True while a new exchange may be started (not closed, broken, or draining).
    [[nodiscard]] virtual bool can_accept_exchange() const noexcept = 0;

    /// Next idle expiration deadline in loop time, or std::nullopt if unbounded.
    [[nodiscard]] virtual std::optional<coro::TimePoint> idle_deadline() const noexcept = 0;

    /// True when past the peer keep-alive deadline or client-side idle deadline.
    [[nodiscard]] virtual bool expired(coro::TimePoint now) const noexcept = 0;

    /// Acquire one RAII exchange lease before suspending on I/O.
    [[nodiscard]] Lease acquire_lease() noexcept {
        on_lease_acquired();
        return Lease{*this};
    }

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

    /// Register the active exchange lease.
    virtual void on_lease_acquired() noexcept = 0;

    /// Release the active exchange lease.
    virtual void on_lease_released() noexcept = 0;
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
