// Self-contained stateless DNS wire-format parser (RFC 1035).
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_PARSER_H
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_PARSER_H

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "domain/dns/record_kind.h"
#include "domain/error/dns_error_info.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/codec/types.h"
#include "infrastructure/dns/codec/wire_name.h"  // IWYU pragma: export — name_matches / decompress_name / present_name

namespace dns {

/// Decode the first question from a DNS packet header+question prefix.
[[nodiscard]] std::expected<Question, domain::DnsErrorInfo> parse_question(std::span<const std::uint8_t> data);

/// Decode a complete wire-format DNS message (header, sections, EDNS0).
/// Set @p copy_rdata to false when callers inspect RDATA through `wire` and
/// `ResourceRecord::rdata_offset` / `rdata_length`.
[[nodiscard]] std::expected<ParsedMessage, domain::DnsErrorInfo> parse_message(std::span<const std::uint8_t> data,
                                                                               bool copy_rdata = true);

/// Parse a DNS response message, apply CNAME-chain owner filtering for @p host,
/// and return the RCODE together with matching ResourceRecords.
[[nodiscard]] std::expected<ParsedResponse, domain::DnsErrorInfo> parse_response(
    std::span<const std::uint8_t> data, std::string_view host = {},
    std::optional<RecordType> type_filter = std::nullopt);

/// Parse a DNS response message, apply CNAME-chain owner filtering for @p host,
/// and format matching answer RDATA into presentation strings.
[[nodiscard]] std::expected<FormattedResponse, domain::DnsErrorInfo> parse_strings(
    std::span<const std::uint8_t> data, std::string_view host = {},
    std::optional<RecordType> type_filter = std::nullopt);

/// Parse a raw DNS response for @p host / @p kind, classify RCODE, and return
/// non-empty formatted records — or NODATA when NOERROR yields no usable records.
[[nodiscard]] std::expected<std::vector<std::string>, domain::DnsErrorInfo> extract_formatted_answers(
    std::span<const std::uint8_t> response, std::string_view host, domain::RecordKind kind);

/// Parse a raw DNS response for @p host / @p kind (A or AAAA), classify RCODE,
/// and return non-empty typed addresses — or NODATA when NOERROR yields none.
[[nodiscard]] std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo> extract_address_answers(
    std::span<const std::uint8_t> response, std::string_view host, domain::RecordKind kind);

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_PARSER_H
