#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_QUERY_UTIL_HPP
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_QUERY_UTIL_HPP

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "domain/error/dns_error.h"
#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/codec/builder.h"
#include "infrastructure/dns/codec/types.h"
#include "support/fmt.hpp"

namespace dns {
namespace detail {

[[nodiscard]] inline std::expected<QueryBuilder, domain::DnsErrorInfo> make_query_builder(
    const std::optional<std::uint16_t> fixed_id) {
    if (fixed_id) {
        return QueryBuilder{*fixed_id};
    }
    return QueryBuilder::with_random_id();
}

[[nodiscard]] inline domain::DnsErrorInfo wrap_build_error(const std::string_view host, domain::DnsErrorInfo error) {
    return domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY,
                                fmt::format(R"(Failed to build a DNS query for "{}": {})", host, error.message)};
}

}  // namespace detail

/// Build a standard DNS query packet with EDNS0 (RFC 6891).
[[nodiscard]] inline std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> build_query(
    const std::string_view host, const RecordType type) {
    return detail::make_query_builder(std::nullopt).and_then([host, type](QueryBuilder builder) {
        return builder.add_question(host, type)
            .add_edns(/*udp_payload_size=*/1232)
            .build()
            .transform_error(
                [host](domain::DnsErrorInfo err) { return detail::wrap_build_error(host, std::move(err)); });
    });
}

/// Build an encrypted-transport DNS query padded to a 128-octet block with
/// EDNS(0) padding (RFC 7830, RFC 8467 §4.1) in a single serialization pass.
[[nodiscard]] inline std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> build_padded_query(
    const std::string_view host, const RecordType type, const std::optional<std::uint16_t> fixed_id = std::nullopt) {
    return detail::make_query_builder(fixed_id).and_then([host, type](QueryBuilder builder) {
        constexpr std::size_t PAD_BLOCK = 128;
        return builder.add_question(host, type)
            .add_edns(/*udp_payload_size=*/512)
            .pad_to_block(PAD_BLOCK)
            .build()
            .transform_error(
                [host](domain::DnsErrorInfo err) { return detail::wrap_build_error(host, std::move(err)); });
    });
}

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_QUERY_UTIL_HPP
