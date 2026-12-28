//
// dns — DNS over HTTPS (RFC 8484), POST through http::exchange + ConnectionPool.
//
// Built on the coroutine HTTP layer, so connection reuse, keep-alive policy,
// and idempotent replay all come from http::exchange/ConnectionPool instead of
// being re-implemented here.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DOH_H
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DOH_H

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "coro/task.hpp"
#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/endpoint/endpoint.h"
#include "infrastructure/dns/endpoint/policy.h"
#include "infrastructure/dns/resolver/resolver.h"

namespace support {
class Uri;
}  // namespace support

namespace http {
class ConnectionPool;
struct Options;
}  // namespace http

namespace domain {
enum class RecordKind;
}  // namespace domain

namespace dns {

/// DNS over HTTPS.
///
/// Ownership: owns one pooled HTTP client (isolating its capacity and
/// bootstrap resolver from unrelated HTTP callers).
/// Failure: expected<raw response, DnsErrorInfo>. Non-2xx is SERVER_REFUSED,
/// except 429/5xx (RETRY). Invalid remote responses are PARSE and permit
/// failover, not same-backend retry. Whole-query retries belong to Dispatcher;
/// a lost reused connection may be repaired/replayed once within the same
/// attempt. Concurrent queries share the client's pool directly (opening an
/// additional connection when HTTP/1.x connections are busy, and multiplexing
/// once HTTP/2 is enabled). The injected policy defaults to a 3s attempt and a
/// 2s per-address connect budget. Internal defects propagate; cancellation
/// releases the connection lease. Body size is capped at 16KiB even for direct
/// construction. Redirects are rejected as a local policy.
/// Thread safety: loop-thread only.
class DohResolver final : public Resolver {
public:
    /// Construct from a validated DohEndpoint.
    DohResolver(const DohEndpoint& endpoint, http::Options options, Policy policy = {});

    /// Convenience overload from an already-parsed URI.
    DohResolver(const support::Uri& endpoint, http::Options options, Policy policy = {});

    ~DohResolver() override;

    DohResolver(const DohResolver&) = delete;
    DohResolver& operator=(const DohResolver&) = delete;
    DohResolver(DohResolver&&) = delete;
    DohResolver& operator=(DohResolver&&) = delete;

    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query(
        std::string host, domain::RecordKind kind) override;

    [[nodiscard]] std::string_view name() const noexcept override { return "DNS-Over-HTTPS"; }

    /// Drop idle connections and retire in-flight ones; the next query reconnects.
    void close() noexcept;

private:
    std::string url_;
    std::unique_ptr<http::Options> options_;
    std::unique_ptr<http::ConnectionPool> pool_;
    Policy policy_;
};

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DOH_H
