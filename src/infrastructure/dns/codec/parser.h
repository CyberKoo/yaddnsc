// Self-contained DNS wire-format parser (RFC 1035).
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_PARSER_H
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_PARSER_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "infrastructure/dns/codec/types.h"
#include "infrastructure/dns/codec/wire_name.h"  // IWYU pragma: export — name_matches / decompress_name / present_name

namespace dns {

/// Parser for raw DNS response packets (wire format, RFC 1035).
///
/// Lifetime: the constructor borrows @p data (stored as `wire_`) without
/// copying the packet buffer; the caller must keep the backing buffer alive for
/// the entire lifetime of the `RecordParser` instance (required by
/// `parse_record()`). Prefer the stateless static helpers (`parse_strings`,
/// `parse_response`, `parse_message`) when an instance is not needed.
class RecordParser {
public:
    explicit RecordParser(std::span<const std::uint8_t> data);

    [[nodiscard]] static Question parse_question(std::span<const std::uint8_t> data);

    [[nodiscard]] size_t record_count() const noexcept;

    [[nodiscard]] std::string parse_record(size_t index) const;

    [[nodiscard]] static ParsedMessage parse_message(std::span<const std::uint8_t> data, bool copy_rdata = true);

    [[nodiscard]] static ParsedResponse parse_response(std::span<const std::uint8_t> data, const std::string& host = {},
                                                       std::optional<RecordType> type_filter = std::nullopt);

    [[nodiscard]] static FormattedResponse parse_strings(std::span<const std::uint8_t> data,
                                                         const std::string& host = {},
                                                         std::optional<RecordType> type_filter = std::nullopt);

    [[nodiscard]] const ParsedMessage& message() const noexcept { return message_; }

    [[nodiscard]] const std::optional<EdnsInfo>& edns() const noexcept { return message_.edns; }

private:
    std::span<const std::uint8_t> wire_;

    [[nodiscard]] static ResourceRecord parse_rr(std::span<const std::uint8_t> data, size_t& offset, bool copy_rdata);

    [[nodiscard]] static std::optional<EdnsInfo> parse_edns(const ResourceRecord& rr,
                                                            std::span<const std::uint8_t> wire);

    ParsedMessage message_;
};

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_PARSER_H
