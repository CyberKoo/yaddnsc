//
// dns — DNS over QUIC (RFC 9250), one persistent QUIC connection per resolver.
//
// The underlying QUIC connection is reused across queries and serialized by an
// AsyncMutex, while each query runs on its own fresh bidirectional QUIC stream
// (RFC 9250 §4.2) with DNS Message ID set to 0 (RFC 9250 §4.2.1), EDNS(0)
// padding to a 128-octet block (RFC 7830 / RFC 8467 §4.1), a two-byte length
// prefix, and ALPN "doq".
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DOQ_H
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DOQ_H

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "coro/async_mutex.hpp"
#include "coro/task.hpp"
#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/endpoint_options.h"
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

/// Transport settings for a QUIC-based resolver endpoint.
struct DoqEndpointOptions : TransportEndpointOptions {
    /// Pre-built QUIC trust context (QuicContext::create_from). Null fails the
    /// QUIC connection closed.
    std::shared_ptr<const net::QuicContext> quic_context{};
    /// QUIC connection factory; null selects the production OpenSSL factory.
    /// Tests inject here.
    std::shared_ptr<net::QuicConnectionFactory> factory{};
};

#if YADDNSC_HAS_DOQ

/// DNS over QUIC (RFC 9250).
///
/// Ownership: owns one persistent QUIC connection (rebuilt on loss) and the
/// mutex that serializes access to it.
/// Failure: expected<raw response, DnsErrorInfo>. Admission waits under the
/// caller scope; the admitted attempt bounds bootstrap and I/O via the injected
/// policy. Cancellation releases the session and propagates. Malformed,
/// oversized, or truncated replies become PARSE; transport/bootstrap failures
/// become CONNECTION. A lost reused connection may be repaired once within the
/// same attempt budget.
/// Thread safety: concurrent queries are serialized by the session mutex; the
/// resolver itself is used from the loop thread only.
class DoqResolver final : public Resolver {
public:
    /// @param host     Endpoint host (IP literal or a name resolved via bootstrap).
    /// @param port     Endpoint UDP port (853 by convention).
    /// @param options  Transport/TLS policy for the endpoint.
    DoqResolver(std::string host, std::uint16_t port, DoqEndpointOptions options);

    ~DoqResolver() noexcept override;

    DoqResolver(const DoqResolver&) = delete;
    DoqResolver& operator=(const DoqResolver&) = delete;
    DoqResolver(DoqResolver&&) = delete;
    DoqResolver& operator=(DoqResolver&&) = delete;

    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query(
        std::string host, domain::RecordKind kind) override;

    [[nodiscard]] std::string_view name() const noexcept override { return "DNS-Over-QUIC"; }

    /// Drop the connection; defer safely while a query holds the session guard.
    /// The next query reconnects. Call on the loop thread only.
    void close() noexcept;

private:
    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query_once(
        std::string host, domain::RecordKind kind);
    void drop_connection() noexcept;

    [[nodiscard]] coro::Task<std::expected<void, domain::DnsErrorInfo>> ensure_connection();

    std::string host_;
    std::uint16_t port_{853};
    DoqEndpointOptions options_;
    coro::AsyncMutex mutex_;
    std::unique_ptr<net::QuicConnection> connection_;
    bool close_requested_{false};
};

#endif  // YADDNSC_HAS_DOQ

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DOQ_H
