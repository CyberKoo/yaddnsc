#ifndef YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_ENDPOINT_H
#define YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_ENDPOINT_H

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "domain/config/dns_config.h"  // IWYU pragma: keep — compiled standalone as a header check, so the include must stay
#include "domain/network/inet_address.h"
#include "support/uri/uri.h"

namespace dns {

/// Validated classic UDP/TCP DNS endpoint (IP literal + nonzero port).
struct ClassicEndpoint {
    domain::InetAddress address{};
    std::uint16_t port{53};
};

/// Validated DNS-over-TLS endpoint (host + nonzero port, RFC 7858).
struct DotEndpoint {
    std::string host{};
    std::uint16_t port{853};
};

/// Validated DNS-over-QUIC endpoint (host + nonzero port != 53, RFC 9250).
struct DoqEndpoint {
    std::string host{};
    std::uint16_t port{853};
};

/// Validated DNS-over-HTTPS endpoint (https URI with nonempty host and nonzero port, RFC 8484).
struct DohEndpoint {
    support::Uri uri;
};

/// Parsed endpoint semantics shared by config validation, composition, and
/// backend assembly. Validates both URI grammar and build-time protocol
/// availability (e.g. "quic://" requires a build with OpenSSL >= 3.2 QUIC).
/// No I/O or logging.
using ResolverEndpoint = std::variant<ClassicEndpoint, DotEndpoint, DoqEndpoint, DohEndpoint>;

/// Human-readable transport label ("classic", "DoT", "DoH", "DoQ").
[[nodiscard]] std::string_view endpoint_kind_label(const ResolverEndpoint& endpoint) noexcept;

/// Redacted diagnostic display string for one parsed endpoint (e.g. "1.1.1.1",
/// "tls://dns.example:853", "https://dns.example").
[[nodiscard]] std::string format_endpoint_for_log(const ResolverEndpoint& endpoint);

/// Parse and validate one configured DNS server entry.
/// Preserves address diagnostic order, including multiple DoH/DoT/DoQ defects.
/// Allocation failures propagate. Safe for independent concurrent calls.
[[nodiscard]] std::expected<ResolverEndpoint, std::vector<std::string>> parse_resolver_endpoint(
    const domain::DnsServer& server);

/// Parse and validate a non-empty list of configured DNS servers in one pass.
/// Returns the first diagnostic message on failure.
[[nodiscard]] std::expected<std::vector<ResolverEndpoint>, std::string> parse_resolver_endpoints(
    std::span<const domain::DnsServer> servers);

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_ENDPOINT_H
