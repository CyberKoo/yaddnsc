#ifndef YADDNSC_SUPPORT_IP_LITERAL_H
#define YADDNSC_SUPPORT_IP_LITERAL_H

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace support::ip_literal {

/// Parse a strict RFC 3986 / POSIX dotted-decimal IPv4 literal.
///
/// Rejects leading zeros ("01"), trailing/leading junk, whitespace, signs, and
/// embedded NUL bytes. Pure length-bounded parsing with no platform C API.
[[nodiscard]] std::optional<std::array<std::uint8_t, 4>> parse_ipv4(std::string_view input) noexcept;

/// Parse a strict RFC 4291 / RFC 3986 IPv6 literal (without zone IDs).
///
/// Supports "::" zero compression and trailing embedded IPv4 notation
/// (e.g. "::ffff:192.0.2.128"). Rejects RFC 6874 zone IDs ("%..."), brackets,
/// whitespace, and embedded NUL bytes.
[[nodiscard]] std::optional<std::array<std::uint8_t, 16>> parse_ipv6(std::string_view input) noexcept;

/// Format 4 IPv4 bytes as dotted-decimal text ("192.0.2.1").
[[nodiscard]] std::string format_ipv4(std::span<const std::uint8_t, 4> bytes);

/// Format 16 IPv6 bytes in canonical RFC 5952 lowercase text.
[[nodiscard]] std::string format_ipv6(std::span<const std::uint8_t, 16> bytes);

}  // namespace support::ip_literal

#endif  // YADDNSC_SUPPORT_IP_LITERAL_H
