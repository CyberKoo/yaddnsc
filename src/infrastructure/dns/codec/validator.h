#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_VALIDATOR_H
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_VALIDATOR_H

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/codec/types.h"  // IWYU pragma: keep — compiled standalone as a header check, so the include must stay

/// Validate a DNS response against its request.
///
/// Checks the local request first, then response ID, opcode, QR, question count
/// and semantic QNAME/QTYPE/QCLASS equality. Names are case-insensitive but
/// preserve label boundaries; compression encoding does not affect equality.
/// A nonzero-RCODE response may omit its question.
///
/// Only header/question bytes are needed, so a truncated RR section can still
/// be matched before transport fallback.
/// @return Success, INVALID_QUERY for an invalid local header/count, or PARSE
///         for an unusable remote response. Allocation failure may propagate.
namespace dns::Validator {

/// Validate a local request header/count and return its decoded question in
/// one pass.
[[nodiscard]] std::expected<Question, domain::DnsErrorInfo> parse_request(std::span<const std::uint8_t> request);

/// Reject an invalid local header/count/question before performing I/O.
/// Allocation failures propagate; input remains borrowed for this call only.
[[nodiscard]] std::expected<void, domain::DnsErrorInfo> validate_query(std::span<const std::uint8_t> request);

/// True for a matching response, false for an unrelated ID/opcode/question.
/// INVALID_QUERY is local; PARSE identifies a malformed response with matching
/// ID/opcode. Callers must check errors, not treat every failure as unrelated.
[[nodiscard]] std::expected<bool, domain::DnsErrorInfo> match_response(std::span<const std::uint8_t> request,
                                                                       std::span<const std::uint8_t> response);

/// The same comparison against an already parsed request question.
[[nodiscard]] std::expected<bool, domain::DnsErrorInfo> match_response(std::span<const std::uint8_t> request,
                                                                       const Question& asked,
                                                                       std::span<const std::uint8_t> response);

[[nodiscard]] std::expected<void, domain::DnsErrorInfo> validate_response(std::span<const std::uint8_t> request,
                                                                          std::span<const std::uint8_t> response);

/// Validate a non-UDP response against its query and reject truncated (TC)
/// replies with a PARSE error identifying @p transport.
[[nodiscard]] std::expected<void, domain::DnsErrorInfo> validate_complete_response(
    std::span<const std::uint8_t> query, std::span<const std::uint8_t> response, std::string_view transport);

/// Narrow a decoded message to the IN answers that answer `host`, and decide
/// whether what is left is a usable answer at all.
///
/// An empty `host` disables owner filtering altogether — the diagnostic mode
/// that hands back every answer of the packet.
[[nodiscard]] std::expected<void, domain::DnsErrorInfo> select_answers(ParsedMessage& message,
                                                                       std::span<const std::uint8_t> wire,
                                                                       const std::string& host,
                                                                       std::optional<RecordType> type_filter);

}  // namespace dns::Validator

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_VALIDATOR_H
