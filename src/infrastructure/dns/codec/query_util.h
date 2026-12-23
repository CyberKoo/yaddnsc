#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_QUERY_UTIL_H
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_QUERY_UTIL_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "infrastructure/dns/codec/builder.h"
#include "infrastructure/dns/codec/types.h"

namespace dns {

/// Build a standard DNS query packet with EDNS0 (RFC 6891).
///
/// Convenience wrapper equivalent to:
/// @code
///   QueryBuilder{}
///       .add_question(host, type)
///       .add_edns(/*udp_payload_size=*/1232)
///       .build();
/// @endcode
///
/// The EDNS0 UDP payload size (1232) follows the RECOMMENDED value from
/// RFC 9267 §2 (1220 for IPv4, 1232 for IPv6; 1232 is the common minimum
/// that works for both address families).
///
/// @param host  The domain name to query (e.g. "example.com").
/// @param type  The DNS record type (e.g. RecordType::A, RecordType::AAAA).
/// @return      A buffer containing the raw DNS query packet bytes.
/// @throws DnsPacketException for invalid wire input; Utils::Random::EntropyError
///         when a secure transaction ID cannot be acquired. Backend and bootstrap
///         boundaries distinguish these as INVALID_QUERY and CONNECTION errors.
///         Dispatcher input preflight uses an explicit-ID builder, not this
///         entropy-acquiring helper; secure-ID failure stays inside an attempt.
[[nodiscard]] inline std::vector<std::uint8_t> build_query(std::string_view host, RecordType type) {
    return QueryBuilder{}.add_question(host, type).add_edns(/*udp_payload_size=*/1232).build();
}

/// Build an encrypted-transport DNS query padded to a 128-octet block with
/// EDNS(0) padding (RFC 7830, RFC 8467 §4.1).
///
/// @param fixed_id  Explicit transaction ID (e.g. 0 for DoQ per RFC 9250 §4.2.1);
///                  when std::nullopt, draws a random ID (DoT).
[[nodiscard]] inline std::vector<std::uint8_t> build_padded_query(
    const std::string_view host, const RecordType type, const std::optional<std::uint16_t> fixed_id = std::nullopt) {
    constexpr std::size_t PAD_BLOCK = 128;
    constexpr std::size_t EDNS_PAD_OVERHEAD = 15;
    const auto base = QueryBuilder{0}.add_question(host, type).build();
    const auto raw_size = base.size() + EDNS_PAD_OVERHEAD;
    const auto pad_length = raw_size % PAD_BLOCK == 0 ? 0 : PAD_BLOCK - raw_size % PAD_BLOCK;
    const EdnsOption padding{12, std::vector<std::uint8_t>(pad_length)};
    auto builder = fixed_id ? QueryBuilder{*fixed_id} : QueryBuilder{};
    return builder.add_question(host, type).add_edns(512, 0, false, std::span(&padding, 1)).build();
}

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_QUERY_UTIL_H
