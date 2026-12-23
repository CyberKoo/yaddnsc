//
// dns — shared transport-endpoint options for encrypted DNS resolvers (DoT / DoQ).
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_ENDPOINT_OPTIONS_H
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_ENDPOINT_OPTIONS_H

#include <vector>

#include "domain/config/dns_config.h"
#include "infrastructure/dns/endpoint/policy.h"
#include "infrastructure/network/address/host_resolver.h"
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
    /// Bootstrap DNS servers used to resolve the endpoint host.
    std::vector<domain::DnsServer> bootstrap_dns{};
    /// Hostname lookup override; empty resolves through bootstrap_dns.
    /// Tests inject here.
    net::HostResolver resolve{};
};

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_ENDPOINT_OPTIONS_H
