#include "ip_literal.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace support::ip_literal {

namespace {

[[nodiscard]] constexpr int hex_digit_value(const char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

void append_decimal_u8(std::string& out, const std::uint8_t value) {
    if (value >= 100) {
        out.push_back(static_cast<char>('0' + value / 100));
        out.push_back(static_cast<char>('0' + (value / 10) % 10));
        out.push_back(static_cast<char>('0' + value % 10));
    } else if (value >= 10) {
        out.push_back(static_cast<char>('0' + value / 10));
        out.push_back(static_cast<char>('0' + value % 10));
    } else {
        out.push_back(static_cast<char>('0' + value));
    }
}

void append_hex_u16(std::string& out, const std::uint16_t value) {
    static constexpr char HEX[] = "0123456789abcdef";
    bool started = false;
    for (int shift = 12; shift >= 0; shift -= 4) {
        const auto nibble = static_cast<std::size_t>((value >> shift) & 0x0FU);
        if (nibble != 0 || started || shift == 0) {
            out.push_back(HEX[nibble]);
            started = true;
        }
    }
}

}  // namespace

std::optional<std::array<std::uint8_t, 4>> parse_ipv4(const std::string_view input) noexcept {
    if (input.empty()) {
        return std::nullopt;
    }

    std::array<std::uint8_t, 4> bytes{};
    std::size_t pos = 0;
    for (std::size_t octet = 0; octet < 4; ++octet) {
        if (octet > 0) {
            if (pos >= input.size() || input[pos] != '.') {
                return std::nullopt;
            }
            ++pos;
        }
        if (pos >= input.size()) {
            return std::nullopt;
        }
        const char first = input[pos];
        if (first < '0' || first > '9') {
            return std::nullopt;
        }
        unsigned value = static_cast<unsigned>(first - '0');
        ++pos;
        std::size_t digits = 1;
        while (pos < input.size() && input[pos] >= '0' && input[pos] <= '9') {
            if (first == '0') {
                return std::nullopt;  // no leading zeros (RFC 3986 / inet_pton)
            }
            if (++digits > 3) {
                return std::nullopt;
            }
            value = value * 10U + static_cast<unsigned>(input[pos] - '0');
            ++pos;
        }
        if (value > 255U) {
            return std::nullopt;
        }
        bytes[octet] = static_cast<std::uint8_t>(value);
    }

    if (pos != input.size()) {
        return std::nullopt;
    }
    return bytes;
}

std::optional<std::array<std::uint8_t, 16>> parse_ipv6(const std::string_view input) noexcept {
    if (input.size() < 2) {
        return std::nullopt;
    }

    std::array<std::uint16_t, 8> groups{};
    std::size_t group_count = 0;
    std::optional<std::size_t> compress_at;
    std::size_t pos = 0;

    if (input[0] == ':') {
        if (input[1] != ':') {
            return std::nullopt;
        }
        compress_at = 0;
        pos = 2;
        if (pos == input.size()) {
            return std::array<std::uint8_t, 16>{};
        }
    }

    while (pos < input.size()) {
        const std::size_t token_start = pos;
        std::uint32_t value = 0;
        std::size_t hex_digits = 0;

        while (pos < input.size()) {
            const int digit = hex_digit_value(input[pos]);
            if (digit < 0) {
                break;
            }
            if (++hex_digits > 4) {
                return std::nullopt;
            }
            value = (value << 4U) | static_cast<std::uint32_t>(digit);
            ++pos;
        }

        // Trailing embedded IPv4 notation ("...::ffff:192.0.2.128").
        if (pos < input.size() && input[pos] == '.') {
            if (group_count > 6) {
                return std::nullopt;
            }
            const auto v4 = parse_ipv4(input.substr(token_start));
            if (!v4) {
                return std::nullopt;
            }
            groups[group_count++] = static_cast<std::uint16_t>((static_cast<std::uint16_t>((*v4)[0]) << 8U) | (*v4)[1]);
            groups[group_count++] = static_cast<std::uint16_t>((static_cast<std::uint16_t>((*v4)[2]) << 8U) | (*v4)[3]);
            pos = input.size();
            break;
        }

        if (hex_digits == 0 || group_count >= 8) {
            return std::nullopt;
        }
        groups[group_count++] = static_cast<std::uint16_t>(value);

        if (pos == input.size()) {
            break;
        }
        if (input[pos] != ':') {
            return std::nullopt;
        }
        ++pos;

        if (pos == input.size()) {
            return std::nullopt;  // dangling single ':'
        }
        if (input[pos] == ':') {
            if (compress_at.has_value()) {
                return std::nullopt;  // more than one "::"
            }
            compress_at = group_count;
            ++pos;
            if (pos == input.size()) {
                break;  // trailing "::"
            }
        }
    }

    std::array<std::uint16_t, 8> expanded{};
    if (compress_at.has_value()) {
        // "::" must compress at least one 16-bit group (RFC 4291 / inet_pton).
        if (group_count >= 8) {
            return std::nullopt;
        }
        const std::size_t head = *compress_at;
        const std::size_t tail = group_count - head;
        const std::size_t zeros = 8 - group_count;
        for (std::size_t i = 0; i < head; ++i) {
            expanded[i] = groups[i];
        }
        for (std::size_t i = 0; i < tail; ++i) {
            expanded[head + zeros + i] = groups[head + i];
        }
    } else {
        if (group_count != 8) {
            return std::nullopt;
        }
        expanded = groups;
    }

    std::array<std::uint8_t, 16> out{};
    for (std::size_t i = 0; i < 8; ++i) {
        out[i * 2] = static_cast<std::uint8_t>(expanded[i] >> 8U);
        out[i * 2 + 1] = static_cast<std::uint8_t>(expanded[i] & 0xFFU);
    }
    return out;
}

std::string format_ipv4(const std::span<const std::uint8_t, 4> bytes) {
    std::string out;
    out.reserve(15);
    for (std::size_t i = 0; i < 4; ++i) {
        if (i > 0) {
            out.push_back('.');
        }
        append_decimal_u8(out, bytes[i]);
    }
    return out;
}

std::string format_ipv6(const std::span<const std::uint8_t, 16> bytes) {
    std::array<std::uint16_t, 8> groups{};
    for (std::size_t i = 0; i < 8; ++i) {
        groups[i] = static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[i * 2]) << 8U) | bytes[i * 2 + 1]);
    }

    // RFC 5952 §5: IPv4-mapped addresses (::ffff:a.b.c.d) use dotted-decimal suffix.
    const bool ipv4_mapped =
        groups[0] == 0 && groups[1] == 0 && groups[2] == 0 && groups[3] == 0 && groups[4] == 0 && groups[5] == 0xFFFFU;
    const std::size_t hex_groups = ipv4_mapped ? 6U : 8U;

    // RFC 5952 §4.2: compress the longest run of >= 2 consecutive zero groups
    // (leftmost wins ties).
    std::size_t best_start = hex_groups;
    std::size_t best_len = 0;
    std::size_t cur_start = 0;
    std::size_t cur_len = 0;
    for (std::size_t i = 0; i < hex_groups; ++i) {
        if (groups[i] == 0) {
            if (cur_len == 0) {
                cur_start = i;
            }
            ++cur_len;
            if (cur_len >= 2 && cur_len > best_len) {
                best_start = cur_start;
                best_len = cur_len;
            }
        } else {
            cur_len = 0;
        }
    }

    std::string out;
    out.reserve(39);
    for (std::size_t i = 0; i < hex_groups;) {
        if (best_len >= 2 && i == best_start) {
            out.append("::");
            i += best_len;
            continue;
        }
        if (i > 0 && !(best_len >= 2 && i == best_start + best_len)) {
            out.push_back(':');
        }
        append_hex_u16(out, groups[i]);
        ++i;
    }

    if (ipv4_mapped) {
        if (best_len < 2 || best_start + best_len < hex_groups) {
            out.push_back(':');
        }
        for (std::size_t i = 0; i < 4; ++i) {
            if (i > 0) {
                out.push_back('.');
            }
            append_decimal_u8(out, bytes[12 + i]);
        }
    }

    return out;
}

}  // namespace support::ip_literal
