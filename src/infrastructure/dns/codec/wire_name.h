//
// dns — leaf wire-format name primitives and question decoding (RFC 1035).
//
// Sits below both parser and validator so their dependency graph stays acyclic.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_WIRE_NAME_H
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_WIRE_NAME_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/codec/types.h"

namespace dns {

/// DNS name equality: ASCII case-insensitive, ignoring the terminal root dot.
[[nodiscard]] bool name_matches(std::string_view first, std::string_view second) noexcept;

/// Decode a wire-format name at `offset`, following compression pointers
/// (RFC 1035 §4.1.4), and advance `offset` past it.
[[nodiscard]] std::expected<std::string, domain::DnsErrorInfo> decompress_name(std::span<const std::uint8_t> wire,
                                                                               std::size_t& offset);

/// Present a name in the same dotted-decimal form decompress_name() produces:
/// a literal dot, backslash or control octet is escaped. Dots stay separators.
[[nodiscard]] std::string present_name(std::string_view name);

/// Decode the first question from a DNS packet header+question prefix without
/// requiring a complete RR section.
[[nodiscard]] std::expected<Question, domain::DnsErrorInfo> decode_first_question(std::span<const std::uint8_t> data);

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_WIRE_NAME_H
