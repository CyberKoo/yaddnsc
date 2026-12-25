//
// dns — shared wire exchanges and response-completeness checks over the
// coroutine transport.
//
// Bootstrap, Classic, DoT, DoH and DoQ share framing/completeness helpers here
// so lower sub-layers stay strictly ordered below resolver/.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_BOOTSTRAP_EXCHANGE_H
#define YADDNSC_INFRASTRUCTURE_DNS_BOOTSTRAP_EXCHANGE_H

#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <vector>

#include "coro/task.hpp"
#include "domain/error/dns_error_info.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/endpoint/policy.h"  // IWYU pragma: keep — Policy default argument requires the complete type

namespace net {
class Stream;
}  // namespace net

namespace dns::detail {

/// One UDP answer: the received bytes, plus whether the datagram was cut off
/// by the receive buffer.
struct UdpAnswer {
    std::vector<std::uint8_t> bytes;
    bool truncated = false;
};

/// Send a 2-byte-length-prefixed DNS query over @p stream and read one complete
/// framed response.
[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> exchange_framed_stream(
    net::Stream& stream, std::span<const std::uint8_t> framed_query, std::string_view transport);

/// Complete a classic exchange within the policy's attempt budget, including
/// UDP-to-TCP fallback.
[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query_classic(
    domain::InetAddress server, std::uint16_t port, std::span<const std::uint8_t> query, Policy policy = {});

/// Send `query` over UDP and return the first matching answer from `server`.
[[nodiscard]] coro::Task<std::expected<UdpAnswer, domain::DnsErrorInfo>> query_udp(domain::InetAddress server,
                                                                                   std::uint16_t port,
                                                                                   std::span<const std::uint8_t> query,
                                                                                   Policy policy = {});

}  // namespace dns::detail

#endif  // YADDNSC_INFRASTRUCTURE_DNS_BOOTSTRAP_EXCHANGE_H
