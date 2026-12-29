//
// http — HTTP/1.x connection slot managed by ConnectionPool or one-shot hops.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_H1_CONNECTION_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_H1_CONNECTION_H

#include <chrono>
#include <cstddef>
#include <cstdint>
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

    [[nodiscard]] bool can_accept_exchange() const noexcept override;

    [[nodiscard]] std::optional<coro::TimePoint> idle_deadline() const noexcept override;

    [[nodiscard]] bool expired(coro::TimePoint now) const noexcept override;

    [[nodiscard]] coro::Task<std::expected<protocol::RawResponse, ExchangeFailure>> exchange(
        const protocol::WireRequest& wire, const Options& options, bool force_close, bool reused) override;

    void close() noexcept override;

protected:
    void on_lease_acquired() noexcept override;
    void on_lease_released() noexcept override;

private:
    enum class State : std::uint8_t {
        IDLE,      ///< Stream open and available for a new exchange.
        ACTIVE,    ///< Exchange currently in flight.
        DRAINING,  ///< Exchange in flight; stream will be dropped on release.
        CLOSED,    ///< Permanently non-reusable; stream already dropped.
    };

    [[nodiscard]] bool is_idle() const noexcept { return state_ != State::ACTIVE && state_ != State::DRAINING; }

    void drop_stream() noexcept;

    std::unique_ptr<net::Stream> stream_;
    std::shared_ptr<const net::TlsContext> tls_context_;
    std::string pending_;
    SessionPolicy policy_;
    State state_{State::CLOSED};
};

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_H1_CONNECTION_H
