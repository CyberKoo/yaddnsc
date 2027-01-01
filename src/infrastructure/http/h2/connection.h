//
// http/h2 — multiplexed HTTP/2 PooledConnection implementation.
//
// Zero nghttp2 dependencies: composes H2StreamTable, H2Session, and H2IoPump
// over a net::Stream providing net::StepStream.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_H2_CONNECTION_H
#define YADDNSC_INFRASTRUCTURE_HTTP_H2_CONNECTION_H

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
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/types.h"
#include "infrastructure/http/types.h"

namespace net {
class Stream;
class TlsContext;
}  // namespace net

namespace http {
class H2Runtime;
}  // namespace http

namespace http::detail {

class H2IoPump;
class H2Session;
class H2StreamTable;

/// Multiplexed HTTP/2 connection slot managed by ConnectionPool.
/// Loop-thread only; multiple concurrent leases may be active simultaneously.
class H2Connection final : public PooledConnection {
public:
    ~H2Connection() noexcept override;

    H2Connection(const H2Connection&) = delete;
    H2Connection& operator=(const H2Connection&) = delete;
    H2Connection(H2Connection&&) = delete;
    H2Connection& operator=(H2Connection&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<H2Connection>, Error> create(
        std::unique_ptr<net::Stream> stream, std::shared_ptr<const net::TlsContext> tls_context,
        std::shared_ptr<const H2Runtime> runtime, std::string scheme, std::string authority,
        std::chrono::seconds idle_timeout = std::chrono::seconds{0});

    [[nodiscard]] bool is_multiplexed() const noexcept override { return true; }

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
        ACTIVE,    ///< Transport/session live; accepts new leases up to stream limit.
        DRAINING,  ///< Existing leases continue; connection drops when active_leases_ reaches 0.
        CLOSED,    ///< Permanently non-reusable; transport/session already dropped.
    };

    H2Connection(std::unique_ptr<net::Stream> stream, std::shared_ptr<const net::TlsContext> tls_context,
                 std::shared_ptr<const H2Runtime> runtime, std::string scheme, std::string authority,
                 std::chrono::seconds idle_timeout) noexcept;

    [[nodiscard]] std::expected<void, Error> initialize();
    void begin_draining() noexcept;
    void drop_connection() noexcept;

    // Declaration order invariant: runtime_ and tls_context_ outlive session_/pump_/stream_.
    std::shared_ptr<const net::TlsContext> tls_context_;
    std::shared_ptr<const H2Runtime> runtime_;
    std::string scheme_;
    std::string authority_;
    std::chrono::seconds idle_timeout_{0};

    std::unique_ptr<net::Stream> stream_;
    std::unique_ptr<H2StreamTable> table_;
    std::unique_ptr<H2Session> session_;
    std::unique_ptr<H2IoPump> pump_;

    std::size_t active_leases_{0};
    std::optional<coro::TimePoint> last_activity_{};
    std::optional<coro::TimePoint> idle_deadline_{};
    State state_{State::CLOSED};
};

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_H2_CONNECTION_H
