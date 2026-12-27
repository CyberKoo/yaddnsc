//
// dns — leaf wire-format name primitives implementation.
//

#include "wire_name.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <utility>

#include <yaddnsc/util/format.hpp>
#include <yaddnsc/util/string_util.hpp>

#include "domain/error/dns_error.h"
#include "support/bytes.hpp"
#include "support/fmt.hpp"

namespace dns {
namespace {

constexpr std::size_t NAME_MAX_BYTES = 255;     // RFC 1035 §2.3.4
constexpr std::uint8_t MAX_LABEL_LENGTH = 63;   // RFC 1035 §2.3.4
constexpr int MAX_POINTER_DEPTH = 32;           // Cycle / indirection limit
constexpr std::size_t QUESTION_FIXED_SIZE = 4;  // QTYPE(2) + QCLASS(2)

[[nodiscard]] std::unexpected<domain::DnsErrorInfo> parse_error(std::string message) {
    return std::unexpected(domain::DnsErrorInfo{domain::DnsError::PARSE, std::move(message)});
}

void append_name_octet(std::string& out, const std::uint8_t byte) {
    if (byte == '.' || byte == '\\' || byte < 32 || byte == 127) {
        out += '\\';
        out += static_cast<char>('0' + byte / 100);
        out += static_cast<char>('0' + (byte / 10) % 10);
        out += static_cast<char>('0' + byte % 10);
    } else {
        out += static_cast<char>(byte);
    }
}

}  // namespace

bool name_matches(std::string_view first, std::string_view second) noexcept {
    if (first.ends_with('.')) {
        first.remove_suffix(1);
    }
    if (second.ends_with('.')) {
        second.remove_suffix(1);
    }
    return yaddnsc::util::iequals(first, second);
}

std::expected<std::string, domain::DnsErrorInfo> decompress_name(const std::span<const std::uint8_t> wire,
                                                                 std::size_t& offset) {
    const auto wire_len = wire.size();
    std::array<std::size_t, MAX_POINTER_DEPTH> visited{};
    std::size_t visited_count = 0;
    std::size_t expanded_size = 1;
    std::string result;
    result.reserve(NAME_MAX_BYTES);

    std::size_t current = offset;
    int indirections = 0;
    bool jumped = false;

    while (true) {
        if (current >= wire_len) {
            return parse_error(
                fmt::format("DNS name decompression: offset {} beyond wire length {}", current, wire_len));
        }

        const auto label_len = wire[current];

        if ((label_len & 0xC0) == 0xC0) {
            if (current + 2 > wire_len) {
                return parse_error(fmt::format("DNS name decompression: pointer at offset {} truncated", current));
            }

            const auto ptr_offset =
                static_cast<std::size_t>(((static_cast<std::size_t>(label_len) & 0x3F) << 8) | wire[current + 1]);

            if (indirections++ >= MAX_POINTER_DEPTH) {
                return parse_error(
                    fmt::format("DNS name decompression: too many indirections ({})", MAX_POINTER_DEPTH));
            }

            const auto seen = std::span{visited}.first(visited_count);
            if (std::ranges::find(seen, ptr_offset) != seen.end()) {
                return parse_error(
                    fmt::format("DNS name decompression: repeated pointer to offset {} (cycle)", ptr_offset));
            }
            visited[visited_count++] = ptr_offset;

            if (!jumped) {
                offset = current + 2;
                jumped = true;
            }
            current = ptr_offset;
            continue;
        }

        if (label_len == 0) [[likely]] {
            if (!jumped) {
                offset = current + 1;
            }
            break;
        }

        if (label_len > MAX_LABEL_LENGTH) {
            return parse_error(
                fmt::format("DNS name decompression: invalid label length {} at offset {}", label_len, current));
        }

        if (!result.empty()) {
            result += '.';
        }

        current++;
        if (current + label_len > wire_len) {
            return parse_error(
                fmt::format("DNS name decompression: label of length {} extends past wire end", label_len));
        }

        for (const auto byte : wire.subspan(current, label_len)) {
            append_name_octet(result, byte);
        }
        current += label_len;
        expanded_size += 1 + label_len;

        if (expanded_size > NAME_MAX_BYTES) {
            return parse_error(fmt::format("DNS name decompression: expanded name exceeds {} bytes", NAME_MAX_BYTES));
        }
    }

    return result;
}

std::string present_name(const std::string_view name) {
    std::string presented;
    presented.reserve(name.size());
    for (const char raw : name) {
        const auto byte = static_cast<unsigned char>(raw);
        if (byte == '.') {
            presented += '.';
        } else {
            append_name_octet(presented, byte);
        }
    }
    return presented;
}

std::expected<Question, domain::DnsErrorInfo> decode_first_question(const std::span<const std::uint8_t> data) {
    std::size_t offset = HEADER_SIZE;
    auto qname = decompress_name(data, offset);
    if (!qname) {
        return std::unexpected(std::move(qname.error()));
    }
    if (offset + QUESTION_FIXED_SIZE > data.size()) {
        return parse_error("DNS question section truncated");
    }
    Question question{};
    question.qname = std::move(*qname);
    question.qtype = support::bytes::read_u16_be(data.subspan(offset));
    question.qclass = support::bytes::read_u16_be(data.subspan(offset + 2));
    return question;
}

}  // namespace dns
