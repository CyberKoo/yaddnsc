//
// http — independent, loop-local LRU connection pool shared across exchanges.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_CONNECTION_POOL_H
#define YADDNSC_INFRASTRUCTURE_HTTP_CONNECTION_POOL_H

#include <chrono>
#include <cstddef>
#include <memory>

namespace http {

namespace detail {
struct ConnectionPoolAccess;
}  // namespace detail

/// Resource limits for a ConnectionPool.
struct PoolOptions {
    /// Maximum number of idle connections retained across all pool keys.
    /// Zero disables caching (every hop opens and closes its own connection).
    std::size_t max_idle_connections{16};
    /// Client-side idle lifetime cap; the earlier of this and any peer
    /// Keep-Alive timeout retires the connection. Zero disables the client-side
    /// idle deadline. Expiration is enforced lazily on subsequent acquisitions
    /// or `close()` (there is no background timer), so idle sockets may remain
    /// open past `idle_timeout` during quiet periods until the next request or
    /// `close()`.
    std::chrono::seconds idle_timeout{std::chrono::seconds{60}};
};

/// Loop-local LRU pool of reusable HTTP connections, independent of request policy.
///
/// Ownership: owns every idle connection and tracks active leases so `close()`
/// removes all entries immediately, closes idle transports synchronously, and
/// defers closing active ones until their in-flight exchanges finish.
/// Destruction requires that all in-flight exchanges have already unwound
/// (violating this terminates in production, with an assertion in Debug).
/// Keying assumption: `HostResolver` and `StreamFactory` are intentionally not
/// part of the pool key — requests sharing one pool for the same origin are
/// assumed to use equivalent resolution and transport policies. Callers with
/// distinct resolver policies (e.g. split-horizon DNS or separate SSRF
/// profiles) should use separate pools.
/// Concurrency: HTTP/1.x opens parallel connections when existing entries for
/// the same key are busy rather than queueing behind a mutex; only idle entries
/// count toward `max_idle_connections` and are eligible for LRU eviction.
/// Lifetime: callers passing a ConnectionPool to `http::exchange` must
/// guarantee the pool outlives every exchange started against it.
/// Thread safety: loop thread only; never accessed concurrently across threads.
class ConnectionPool {
public:
    explicit ConnectionPool(PoolOptions policy = {});
    ~ConnectionPool() noexcept;

    ConnectionPool(const ConnectionPool&) = delete;
    ConnectionPool& operator=(const ConnectionPool&) = delete;
    ConnectionPool(ConnectionPool&&) = delete;
    ConnectionPool& operator=(ConnectionPool&&) = delete;

    /// Close all idle connections immediately and defer closing active ones
    /// until their active exchanges unwind. The pool remains usable afterwards.
    void close() noexcept;

    [[nodiscard]] const PoolOptions& policy() const noexcept;
    [[nodiscard]] std::size_t idle_connection_count() const noexcept;
    [[nodiscard]] std::size_t active_connection_count() const noexcept;

private:
    friend struct detail::ConnectionPoolAccess;

    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_CONNECTION_POOL_H
