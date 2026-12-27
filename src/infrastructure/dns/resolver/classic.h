//
// dns — classic resolver: UDP query with a TCP retry when the answer is truncated.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_CLASSIC_H
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_CLASSIC_H

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

#include "domain/network/inet_address.h"
#include "infrastructure/dns/endpoint/endpoint.h"
#include "infrastructure/dns/endpoint/policy.h"
#include "infrastructure/dns/resolver/resolver.h"

namespace dns {

/// Classic DNS over UDP, with the RFC 1035 §4.2.2 TCP retry on truncation.
///
/// Ownership: the server address is copied at construction; a socket is opened
/// per query, so a resolver holds no connection state and needs no teardown.
/// Failure: expected<raw response, DnsErrorInfo>.
class ClassicResolver final : public Resolver {
public:
    /// Throws std::invalid_argument for port zero.
    explicit ClassicResolver(ClassicEndpoint endpoint, Policy policy = {})
        : server_(endpoint.address), port_(endpoint.port), policy_(policy) {
        if (port_ == 0) {
            throw std::invalid_argument("Classic DNS port must not be zero");
        }
    }

    /// Convenience overload from raw address and port.
    ClassicResolver(domain::InetAddress server, std::uint16_t port, Policy policy = {})
        : ClassicResolver(ClassicEndpoint{.address = server, .port = port}, policy) {}

    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query(
        std::string host, domain::RecordKind kind) override;

    [[nodiscard]] std::string_view name() const noexcept override { return "Classic"; }

    [[nodiscard]] const domain::InetAddress& server() const noexcept { return server_; }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

private:
    domain::InetAddress server_;
    std::uint16_t port_{53};
    Policy policy_;
};

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_CLASSIC_H
