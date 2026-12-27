//
// Classic DNS length framing (RFC 1035 section 4.2.2).
//
// A DNS message sent over stream transports (classic TCP, DoT, DoQ) carries a
// two-byte big-endian length prefix ahead of the payload. Every framed path
// encodes and decodes through here, so the wire limit and prefix encoding have
// one definition.
//
// This header is pure byte manipulation: it performs no I/O and attaches no
// resolver identity or error context. Callers translate FrameError into their
// own DnsErrorInfo.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_FRAMING_HPP
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_FRAMING_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <span>
#include <vector>

#include "infrastructure/dns/codec/types.h"
#include "support/bytes.hpp"

namespace dns {

/// Largest DNS message accepted on the classic UDP path — the receive buffer
/// size for one datagram.
inline constexpr std::size_t MAX_MESSAGE_SIZE = 4096;

/// Largest DNS message accepted from any server, on every framed/HTTP transport
/// (classic TCP, DoT, DoQ and — as the HTTP body cap — DoH). The 16-bit prefix
/// allows 65535 octets (RFC 1035 §4.2.2) and RFC 8484 imposes no tighter bound,
/// but a DDNS A/AAAA answer is a few hundred octets even with RFC 8467
/// padding, so 16 KiB turns away a broken or hostile server long before the
/// protocol ceiling — and long before the HTTP client's far larger default
/// body limit — without rejecting a legitimate answer.
inline constexpr std::size_t MAX_RESPONSE_SIZE = 16 * 1024;

/// Why a framed message length could not be encoded or decoded.
enum class FrameError {
    MESSAGE_TOO_LARGE,  ///< payload past the 16-bit prefix's range, or an announced length past MAX_RESPONSE_SIZE
    INVALID_LENGTH,     ///< announced length is 0
    TRUNCATED,          ///< framed buffer has fewer than the 2 prefix octets
    LENGTH_MISMATCH,    ///< payload byte count does not match the announced length
};

/// Prepend the two-byte big-endian length prefix to @p message.
///
/// @returns MESSAGE_TOO_LARGE when @p message exceeds 65535 bytes.
[[nodiscard]] inline std::expected<std::vector<std::uint8_t>, FrameError> frame_message(
    const std::span<const std::uint8_t> message) {
    if (message.size() > std::numeric_limits<std::uint16_t>::max()) {
        return std::unexpected(FrameError::MESSAGE_TOO_LARGE);
    }

    std::vector<std::uint8_t> framed(2 + message.size());
    support::bytes::write_u16_be(std::span<std::uint8_t>{framed}.first(2), static_cast<std::uint16_t>(message.size()));
    if (!message.empty()) {
        std::memcpy(framed.data() + 2, message.data(), message.size());
    }
    return framed;
}

/// Read the two-byte big-endian length prefix.
///
/// @returns INVALID_LENGTH for a zero length and MESSAGE_TOO_LARGE when the
/// announced length exceeds MAX_RESPONSE_SIZE — well below the 65535 the
/// prefix could encode (RFC 1035 §4.2.2), see the constant's rationale.
[[nodiscard]] inline std::expected<std::size_t, FrameError> read_length(const std::span<const std::uint8_t, 2> prefix) {
    const std::size_t length = support::bytes::read_u16_be(prefix);
    if (length == 0) {
        return std::unexpected(FrameError::INVALID_LENGTH);
    }
    if (length > MAX_RESPONSE_SIZE) {
        return std::unexpected(FrameError::MESSAGE_TOO_LARGE);
    }
    return length;
}

/// Validate a complete length-prefixed DNS message in place and return a
/// zero-copy view of its unframed payload.
[[nodiscard]] inline std::expected<std::span<const std::uint8_t>, FrameError> unframe_message(
    const std::span<const std::uint8_t> framed) {
    if (framed.size() < 2) {
        return std::unexpected(FrameError::TRUNCATED);
    }
    return read_length(framed.first<2>())
        .and_then([framed](const std::size_t length) -> std::expected<std::span<const std::uint8_t>, FrameError> {
            if (framed.size() != length + 2) {
                return std::unexpected(FrameError::LENGTH_MISMATCH);
            }
            return framed.subspan(2);
        });
}

namespace detail {
/// True when the response header has the TC bit set; short headers are false.
[[nodiscard]] inline bool is_truncated(std::span<const std::uint8_t> response) noexcept {
    return response.size() >= HEADER_SIZE && (response[2] & 0x02) != 0;
}
}  // namespace detail
}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_FRAMING_HPP
