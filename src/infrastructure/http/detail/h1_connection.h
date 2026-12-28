//
// http — HTTP/1.x connection slot managed by ConnectionPool or one-shot hops.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_H1_CONNECTION_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_H1_CONNECTION_H

#include <chrono>
#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <string>

#include "coro/task.hpp"
#include "coro/time.h"
#include "infrastructure/http/detail/pooled_connection.h"
#include "infrastructure/http/detail/session_policy.h"
#include "infrastructure/http/protocol/exchange.h"
#include "infrastructure/http/types.h"

namespace net {
class Stream;
class TlsContext;
}  // namespace net

namespace http::detail {

/// Non-multiplexed HTTP/1.x connection over a single connected net::Stream.
///
/// Ownership: owns the stream and its read carry-over buffer; holds a shared
/// reference to the TLS context used by the stream so the pool key's raw
/// context identity remains valid while this connection is pooled.
/// Thread safety: loop thread only; at most one exchange may be active at once.
class H1Connection final : public PooledConnection {
public:
    H1Connection(std::unique_ptr<net::Stream> stream, std::shared_ptr<const net::TlsContext> tls_context,
                 std::chrono::seconds idle_timeout = std::chrono::seconds{0}) noexcept;
    ~H1Connection() noexcept override;

    H1Connection(const H1Connection&) = delete;
    H1Connection& operator=(const H1Connection&) = delete;
    H1Connection(H1Connection&&) = delete;
    H1Connection& operator=(H1Connection&&) = delete;

    [[nodiscard]] bool multiplexed() const noexcept override { return false; }

    [[nodiscard]] bool can_accept_exchange() const noexcept override;

    [[nodiscard]] bool idle() const noexcept override { return !active_; }

    [[nodiscard]] std::size_t active_exchanges() const noexcept override { return active_ ? 1U : 0U; }

    [[nodiscard]] bool expired(coro::TimePoint now) const noexcept override;

    void begin_exchange() noexcept override;
    void end_exchange() noexcept override;

    [[nodiscard]] coro::Task<std::expected<protocol::RawResponse, ExchangeFailure>> exchange(
        const protocol::WireRequest& wire, const Options& options, bool force_close, bool reused) override;

    void close() noexcept override;

private:
    void drop_stream() noexcept;

    std::unique_ptr<net::Stream> stream_;
    std::shared_ptr<const net::TlsContext> tls_context_;
    std::chrono::seconds idle_timeout_{std::chrono::seconds{0}};
    std::string pending_;
    SessionPolicy policy_;
    std::optional<coro::TimePoint> idle_deadline_{};
    /// Lifecycle invariants (loop thread only): `broken_` and `closed_` are
    /// monotonic, and `close_requested_` implies `closed_ && active_`.
    bool active_{false};
    bool broken_{false};
    bool closed_{false};
    bool close_requested_{false};
};

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_H1_CONNECTION_H
