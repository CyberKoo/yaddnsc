#include "json_lexer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace Config::Diagnostic::detail {
namespace {

[[nodiscard]] int hex_digit(const char c) noexcept {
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

[[nodiscard]] bool parse_hex4(const std::string_view text, const std::size_t pos, std::uint32_t& out) noexcept {
    if (pos + 4 > text.size()) {
        return false;
    }
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const int nibble = hex_digit(text[pos + i]);
        if (nibble < 0) {
            return false;
        }
        value = (value << 4U) | static_cast<std::uint32_t>(nibble);
    }
    out = value;
    return true;
}

void append_utf8(std::string& out, const std::uint32_t codepoint) {
    if (codepoint <= 0x7FU) {
        out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (codepoint >> 6U)));
        out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    } else if (codepoint <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (codepoint >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (codepoint >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    }
}

[[nodiscard]] bool is_boundary(const std::string_view buffer, const std::size_t at) noexcept {
    return at == buffer.size() || is_space(buffer[at]) || buffer[at] == ',' || buffer[at] == ']' || buffer[at] == '}';
}

[[nodiscard]] bool is_digit(const std::string_view buffer, const std::size_t at) noexcept {
    return at < buffer.size() && buffer[at] >= '0' && buffer[at] <= '9';
}

}  // namespace

bool is_space(const char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

JsonKind classify(const char c) noexcept {
    switch (c) {
        case '"':
            return JsonKind::STRING;
        case '{':
            return JsonKind::OBJECT;
        case '[':
            return JsonKind::ARRAY;
        case 't':
        case 'f':
            return JsonKind::BOOLEAN;
        case 'n':
            return JsonKind::NULL_VALUE;
        default:
            if ((c >= '0' && c <= '9') || c == '-') {
                return JsonKind::NUMBER;
            }
            return JsonKind::UNEXPECTED;
    }
}

JsonKind value_kind(const std::string_view buffer, const std::size_t start) noexcept {
    const auto kind = classify(buffer[start]);
    if (kind == JsonKind::BOOLEAN || kind == JsonKind::NULL_VALUE) {
        const std::string_view literal = buffer[start] == 't' ? "true" : buffer[start] == 'f' ? "false" : "null";
        return buffer.substr(start).starts_with(literal) && is_boundary(buffer, start + literal.size())
                   ? kind
                   : JsonKind::UNEXPECTED;
    }
    if (kind != JsonKind::NUMBER) {
        return kind;
    }
    std::size_t i = start;
    if (buffer[i] == '-') {
        ++i;
    }
    if (!is_digit(buffer, i)) {
        return JsonKind::UNEXPECTED;
    }
    if (buffer[i] == '0') {
        ++i;
    } else {
        while (is_digit(buffer, i)) {
            ++i;
        }
    }
    if (i < buffer.size() && buffer[i] == '.') {
        if (!is_digit(buffer, ++i)) {
            return JsonKind::UNEXPECTED;
        }
        while (is_digit(buffer, i)) {
            ++i;
        }
    }
    if (i < buffer.size() && (buffer[i] == 'e' || buffer[i] == 'E')) {
        ++i;
        if (i < buffer.size() && (buffer[i] == '+' || buffer[i] == '-')) {
            ++i;
        }
        if (!is_digit(buffer, i)) {
            return JsonKind::UNEXPECTED;
        }
        while (is_digit(buffer, i)) {
            ++i;
        }
    }
    return is_boundary(buffer, i) ? kind : JsonKind::UNEXPECTED;
}

NextToken next_token(const std::string_view buffer, const std::size_t offset) noexcept {
    for (std::size_t i = std::min(offset, buffer.size()); i < buffer.size(); ++i) {
        if (is_space(buffer[i])) {
            continue;
        }
        return {.offset = i, .kind = value_kind(buffer, i)};
    }
    return {};
}

std::pair<std::size_t, std::size_t> line_column(const std::string_view buffer, const std::size_t offset) noexcept {
    std::size_t line{1};
    std::size_t column{1};
    for (std::size_t i = 0; i < offset && i < buffer.size(); ++i) {
        if (buffer[i] == '\n') {
            ++line;
            column = 1;
        } else {
            ++column;
        }
    }
    return {line, column};
}

bool decode_json_string(const std::string_view inner, std::string& out) {
    out.clear();
    out.reserve(inner.size());
    for (std::size_t i = 0; i < inner.size(); ++i) {
        const char c = inner[i];
        if (static_cast<unsigned char>(c) < 0x20U) {
            return false;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (++i >= inner.size()) {
            return false;
        }
        switch (inner[i]) {
            case '"':
            case '\\':
            case '/':
                out.push_back(inner[i]);
                break;
            case 'b':
                out.push_back('\b');
                break;
            case 'f':
                out.push_back('\f');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'u': {
                std::uint32_t unit = 0;
                if (!parse_hex4(inner, i + 1, unit)) {
                    return false;
                }
                i += 4;
                if (unit >= 0xD800U && unit <= 0xDBFFU) {
                    if (i + 6 >= inner.size() || inner[i + 1] != '\\' || inner[i + 2] != 'u') {
                        return false;
                    }
                    std::uint32_t low = 0;
                    if (!parse_hex4(inner, i + 3, low) || low < 0xDC00U || low > 0xDFFFU) {
                        return false;
                    }
                    i += 6;
                    unit = 0x10000U + (((unit - 0xD800U) << 10U) | (low - 0xDC00U));
                } else if (unit >= 0xDC00U && unit <= 0xDFFFU) {
                    return false;
                }
                append_utf8(out, unit);
                break;
            }
            default:
                return false;
        }
    }
    return true;
}

StringToken scan_string(const std::string_view buffer, const std::size_t start, const std::size_t limit) noexcept {
    bool malformed{false};
    for (std::size_t i = start + 1; i < buffer.size() && i <= limit; ++i) {
        const char c = buffer[i];
        if (c == '"') {
            return {.end = i, .malformed = malformed};
        }
        if (static_cast<unsigned char>(c) < 0x20U) {
            malformed = true;
        }
        if (c != '\\') {
            continue;
        }
        if (++i >= buffer.size()) {
            return {.end = buffer.size(), .malformed = true};
        }
        const char escaped = buffer[i];
        if (escaped == 'u') {
            for (std::size_t digit = 0; digit < 4; ++digit) {
                if (++i >= buffer.size()) {
                    return {.end = buffer.size(), .malformed = true};
                }
                if (hex_digit(buffer[i]) < 0) {
                    malformed = true;
                }
            }
        } else if (std::string_view{R"("\/bfnrt)"}.find(escaped) == std::string_view::npos) {
            malformed = true;
        }
    }
    return {.end = std::min(buffer.size(), limit + (limit < buffer.size() ? 1U : 0U)),
            .malformed = malformed || limit >= buffer.size()};
}

}  // namespace Config::Diagnostic::detail
