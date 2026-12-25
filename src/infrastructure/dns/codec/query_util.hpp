#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_QUERY_UTIL_HPP
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_QUERY_UTIL_HPP

#include <cstddef>
#include <cstdint>
#include <expected>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "domain/error/dns_error.h"
#include "domain/error/dns_error_info.h"
#include "infrastructure/crypto/random.hpp"
#include "infrastructure/dns/codec/builder.h"
#include "infrastructure/dns/codec/dns_packet_exception.h"
#include "infrastructure/dns/codec/types.h"
#include "support/fmt.hpp"

namespace dns {
namespace detail {

[[nodiscard]] constexpr std::size_t encoded_name_wire_length(std::string_view host) noexcept {
    if (host.ends_with('.')) {
        host.remove_suffix(1);
    }
    return host.empty() ? 1U : host.size() + 2U;
}

}  // namespace detail

/// Build a standard DNS query packet with EDNS0 (RFC 6891).
[[nodiscard]] inline std::vector<std::uint8_t> build_query(std::string_view host, RecordType type) {
    return QueryBuilder{}.add_question(host, type).add_edns(/*udp_payload_size=*/1232).build();
}

/// Build an encrypted-transport DNS query padded to a 128-octet block with
/// EDNS(0) padding (RFC 7830, RFC 8467 §4.1) in a single serialization pass.
[[nodiscard]] inline std::vector<std::uint8_t> build_padded_query(
    const std::string_view host, const RecordType type, const std::optional<std::uint16_t> fixed_id = std::nullopt) {
    constexpr std::size_t PAD_BLOCK = 128;
    constexpr std::size_t QUESTION_TRAILER_SIZE = 4;  // QTYPE + QCLASS
    constexpr std::size_t EDNS_PAD_OVERHEAD = 15;     // OPT(11) + Padding option header(4)
    const std::size_t raw_size =
        HEADER_SIZE + detail::encoded_name_wire_length(host) + QUESTION_TRAILER_SIZE + EDNS_PAD_OVERHEAD;
    const std::size_t pad_length = raw_size % PAD_BLOCK == 0 ? 0 : PAD_BLOCK - raw_size % PAD_BLOCK;
    const EdnsOption padding{12, std::vector<std::uint8_t>(pad_length)};
    auto builder = fixed_id ? QueryBuilder{*fixed_id} : QueryBuilder{};
    return builder.add_question(host, type).add_edns(512, 0, false, std::span(&padding, 1)).build();
}

/// Non-throwing boundary wrapper around build_query(): translates EntropyError
/// to CONNECTION and DnsPacketException to INVALID_QUERY, while letting
/// std::bad_alloc propagate.
[[nodiscard]] inline std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> try_build_query(
    const std::string_view host, const RecordType type) {
    try {
        return build_query(host, type);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const crypto::EntropyError& error) {
        return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONNECTION, error.what()});
    } catch (const DnsPacketException& error) {
        return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY,
                                 fmt::format(R"(Failed to build a DNS query for "{}": {})", host, error.what())});
    }
}

/// Non-throwing boundary wrapper around build_padded_query().
[[nodiscard]] inline std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> try_build_padded_query(
    const std::string_view host, const RecordType type, const std::optional<std::uint16_t> fixed_id = std::nullopt) {
    try {
        return build_padded_query(host, type, fixed_id);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const crypto::EntropyError& error) {
        return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONNECTION, error.what()});
    } catch (const DnsPacketException& error) {
        return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY,
                                 fmt::format(R"(Failed to build a DNS query for "{}": {})", host, error.what())});
    }
}

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_QUERY_UTIL_HPP
