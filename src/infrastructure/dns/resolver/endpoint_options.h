//
// dns — shared transport-endpoint options for encrypted DNS resolvers (DoT / DoQ).
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_ENDPOINT_OPTIONS_H
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_ENDPOINT_OPTIONS_H

#include <span>
#include <string_view>
#include <utility>

#include "domain/config/dns_config.h"  // IWYU pragma: keep — make_bootstrap_resolver({}) constructs std::vector<domain::DnsServer>
#include "infrastructure/dns/bootstrap/bootstrap.h"
#include "infrastructure/dns/endpoint/policy.h"
#include "infrastructure/network/address/host_resolver.h"
#include "infrastructure/network/transport/dial.hpp"
#include "infrastructure/network/transport/options.h"

namespace dns {

/// Common settings shared by TLS- and QUIC-based DNS resolvers.
struct TransportEndpointOptions {
    /// Local budgets for admitted queries and bootstrap scheduling.
    Policy policy{};
    /// Outbound interface binding.
    net::ConnectOptions connect{};
    /// TLS policy; each resolver fills in its ALPN and defaults SNI to a named
    /// endpoint host (never an IP literal, RFC 6066 §3).
    net::TlsOptions tls{};
    /// Hostname lookup function for resolving named endpoints. When empty, the
    /// resolver normalizes it to an empty-server bootstrap resolver at
    /// construction (IP literals succeed, hostnames fail fast).
    net::HostResolver resolve{};
};

namespace detail {

/// Apply common encrypted-endpoint defaults in one place: protocol ALPN,
/// RFC 6066 §3 SNI resolution, and fallback empty bootstrap resolver.
inline void normalize_transport_options(TransportEndpointOptions& options, const std::string_view endpoint_host,
                                        const std::span<const unsigned char> alpn) {
    options.tls.alpn_proto.assign(alpn.begin(), alpn.end());
    options.tls = net::resolve_sni(std::move(options.tls), endpoint_host);
    if (!options.resolve) {
        options.resolve = make_bootstrap_resolver({}, options.policy);
    }
}

}  // namespace detail

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_ENDPOINT_OPTIONS_H
