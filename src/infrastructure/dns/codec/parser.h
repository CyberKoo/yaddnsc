// Self-contained DNS wire-format parser (RFC 1035).
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_PARSER_H
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_PARSER_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/codec/types.h"
#include "infrastructure/dns/codec/wire_name.h"  // IWYU pragma: export — name_matches / decompress_name / present_name

namespace dns {

/// Parser for raw DNS response packets (wire format, RFC 1035).
///
/// Lifetime: `create()` borrows @p data (stored as `wire_`) without copying
/// the packet buffer; the caller must keep the backing buffer alive for the
/// entire lifetime of the `RecordParser` instance (required by
/// `parse_record()`). Prefer the stateless static helpers (`parse_strings`,
/// `parse_response`, `parse_message`) when an instance is not needed.
class RecordParser {
public:
    [[nodiscard]] static std::expected<RecordParser, domain::DnsErrorInfo> create(std::span<const std::uint8_t> data);

    [[nodiscard]] static std::expected<Question, domain::DnsErrorInfo> parse_question(
        std::span<const std::uint8_t> data);

    [[nodiscard]] size_t record_count() const noexcept;

    [[nodiscard]] std::expected<std::string, domain::DnsErrorInfo> parse_record(size_t index) const;

    [[nodiscard]] static std::expected<ParsedMessage, domain::DnsErrorInfo> parse_message(
        std::span<const std::uint8_t> data, bool copy_rdata = true);

    [[nodiscard]] static std::expected<ParsedResponse, domain::DnsErrorInfo> parse_response(
        std::span<const std::uint8_t> data, std::string_view host = {},
        std::optional<RecordType> type_filter = std::nullopt);

    [[nodiscard]] static std::expected<FormattedResponse, domain::DnsErrorInfo> parse_strings(
        std::span<const std::uint8_t> data, std::string_view host = {},
        std::optional<RecordType> type_filter = std::nullopt);

    [[nodiscard]] const ParsedMessage& message() const noexcept { return message_; }

    [[nodiscard]] const std::optional<EdnsInfo>& edns() const noexcept { return message_.edns; }

private:
    RecordParser(std::span<const std::uint8_t> data, ParsedMessage message) noexcept;

    std::span<const std::uint8_t> wire_;

    [[nodiscard]] static std::expected<ResourceRecord, domain::DnsErrorInfo> parse_rr(
        std::span<const std::uint8_t> data, size_t& offset, bool copy_rdata);

    [[nodiscard]] static std::expected<EdnsInfo, domain::DnsErrorInfo> parse_edns(const ResourceRecord& rr,
                                                                                  std::span<const std::uint8_t> wire);

    ParsedMessage message_;
};

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_PARSER_H
