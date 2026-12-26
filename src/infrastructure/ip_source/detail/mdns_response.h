//
// mDNS response filtering shared by MdnsIpSource and its unit tests.
//
#ifndef YADDNSC_INFRASTRUCTURE_IP_SOURCE_DETAIL_MDNS_RESPONSE_H
#define YADDNSC_INFRASTRUCTURE_IP_SOURCE_DETAIL_MDNS_RESPONSE_H

#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <vector>

#include "domain/error/dns_error_info.h"
#include "domain/network/inet_address.h"

namespace domain {
enum class RecordKind;
}

namespace ipsource {
/// Parse one DNS datagram and return matching A/AAAA answers for hostname.
/// Non-A/AAAA record kinds return INVALID_QUERY; malformed packets return
/// PARSE; allocation and internal defects propagate.
[[nodiscard]] std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo> parse_response(
    std::span<const std::uint8_t> packet, std::string_view hostname, domain::RecordKind type);
}  // namespace ipsource

#endif  // YADDNSC_INFRASTRUCTURE_IP_SOURCE_DETAIL_MDNS_RESPONSE_H
