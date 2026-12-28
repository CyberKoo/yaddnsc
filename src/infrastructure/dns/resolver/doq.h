//
// dns — DNS over QUIC (RFC 9250), one persistent QUIC connection per resolver.
//
// The underlying QUIC connection is reused and multiplexed across concurrent
// queries: each query opens its own fresh bidirectional QUIC stream
// (RFC 9250 §4.2) with DNS Message ID set to 0 (RFC 9250 §4.2.1), EDNS(0)
// padding to a 128-octet block (RFC 7830 / RFC 8467 §4.1), a two-byte length
// prefix, and ALPN "doq".
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DOQ_H
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DOQ_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "coro/async_mutex.hpp"
#include "coro/task.hpp"
#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/endpoint/endpoint.h"
#include "infrastructure/dns/resolver/endpoint_options.h"
#include "infrastructure/dns/resolver/resolver.h"

#include "config_cmake.h"

namespace net {
class QuicConnection;
class QuicConnectionFactory;
class QuicContext;
}  // namespace net

namespace domain {
enum class RecordKind;
}  // namespace domain

namespace dns {

/// Transport settings for a DNS-over-QUIC endpoint.
struct DoqOptions : TransportEndpointOptions {
    /// Pre-built QUIC trust context (QuicContext::create_from). Null fails the
    /// QUIC connection closed.
    std::shared_ptr<const net::QuicContext> quic_context{};
    /// QUIC connection factory; null selects the production OpenSSL factory.
    /// Tests inject here.
    std::shared_ptr<net::QuicConnectionFactory> factory{};
};

#if YADDNSC_HAS_QUIC

/// DNS over QUIC (RFC 9250).
///
/// Ownership: owns one persistent QUIC connection (rebuilt on loss) shared by
/// concurrent in-flight streams, and a mutex that serializes connection setup.
/// Failure: expected<raw response, DnsErrorInfo>. Waiting on an in-progress
/// connection setup happens under caller admission, outside the attempt budget
/// (consistent with DoT and DoH). Each admitted attempt bounds bootstrap and
/// I/O via the injected policy. Cancelling one query resets only its stream
/// and propagates without dropping sibling queries; peer stream resets are
/// isolated to the failing query without dropping the shared connection (while
/// stream-limit backpressure waits for MAX_STREAMS credit within the attempt
/// budget), and RFC 9250 §4.3 error codes are mapped by category
/// (DOQ_PROTOCOL_ERROR -> PARSE; DOQ_EXCESSIVE_LOAD / DOQ_INTERNAL_ERROR /
/// DOQ_REQUEST_CANCELLED -> RETRY). Malformed, oversized, or truncated replies
/// become PARSE; transport/bootstrap/TLS failures become CONNECTION. A lost
/// reused connection may be repaired once within the same attempt budget unless
/// the peer closed it with DOQ_PROTOCOL_ERROR or DOQ_EXCESSIVE_LOAD.
/// Thread safety: loop thread only; multiple queries may execute concurrently
/// on the same connection.
class DoqResolver final : public Resolver {
public:
    /// Construct from a validated DoqEndpoint and transport options.
    explicit DoqResolver(DoqEndpoint endpoint, DoqOptions options = {});

    /// Convenience overload from host, port, and options.
    DoqResolver(std::string host, std::uint16_t port, DoqOptions options = {})
        : DoqResolver(DoqEndpoint{.host = std::move(host), .port = port}, std::move(options)) {}

    ~DoqResolver() noexcept override;

    DoqResolver(const DoqResolver&) = delete;
    DoqResolver& operator=(const DoqResolver&) = delete;
    DoqResolver(DoqResolver&&) = delete;
    DoqResolver& operator=(DoqResolver&&) = delete;

    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query(
        std::string host, domain::RecordKind kind) override;

    [[nodiscard]] std::string_view name() const noexcept override { return "DNS-Over-QUIC"; }

    /// Drop the connection; defer safely while queries are in flight.
    /// The next query reconnects. Call on the loop thread only.
    void close() noexcept;

private:
    struct InFlightGuard;

    struct AcquiredConnection {
        std::shared_ptr<net::QuicConnection> connection;
        std::uint64_t epoch{0};
        bool reused{false};
    };

    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query_once(
        std::string host, domain::RecordKind kind, std::optional<coro::AsyncMutex::Guard>& connect_guard);
    void drop_connection() noexcept;

    [[nodiscard]] coro::Task<std::expected<AcquiredConnection, domain::DnsErrorInfo>> ensure_connection(
        std::optional<coro::AsyncMutex::Guard>& initial_guard);

    std::string host_;
    std::uint16_t port_{853};
    DoqOptions options_;
    coro::AsyncMutex connect_mutex_;
    std::shared_ptr<net::QuicConnection> connection_;
    std::uint64_t connection_epoch_{0};
    std::size_t in_flight_{0};
    bool close_requested_{false};
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DOQ_H
