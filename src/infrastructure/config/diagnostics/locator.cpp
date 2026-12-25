#include "locator.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Config::Diagnostic {
namespace {

enum class ScanState { KEY, COLON, VALUE, SEPARATOR };
enum class ContainerKind { OBJECT, ARRAY };

[[nodiscard]] constexpr char closing_delimiter(const ContainerKind kind) noexcept {
    return kind == ContainerKind::OBJECT ? '}' : ']';
}

[[nodiscard]] constexpr JsonKind container_json_kind(const ContainerKind kind) noexcept {
    return kind == ContainerKind::OBJECT ? JsonKind::OBJECT : JsonKind::ARRAY;
}

/// Paths live in one component stack, not in a copied string per container.
struct Frame {
    ContainerKind container{ContainerKind::OBJECT};
    std::size_t path_size{};
    std::size_t index{};
    ScanState state{ScanState::VALUE};
    bool value_complete{false};
    bool separator_seen{false};
    std::string key;
    std::size_t key_open{};
};

constexpr std::size_t NO_OFFSET = static_cast<std::size_t>(-1);

[[nodiscard]] bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/// JSON kind named by a single character.
[[nodiscard]] JsonKind classify(char c) noexcept {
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

/// Recognize only a local scalar token, not the validity of the document.
/// A prefix such as `tru` or `2x` is not evidence of a JSON type mismatch.
[[nodiscard]] JsonKind value_kind(std::string_view buffer, std::size_t start) noexcept {
    const auto kind = classify(buffer[start]);
    const auto boundary = [buffer](std::size_t at) noexcept {
        return at == buffer.size() || is_space(buffer[at]) || buffer[at] == ',' || buffer[at] == ']' ||
               buffer[at] == '}';
    };
    if (kind == JsonKind::BOOLEAN || kind == JsonKind::NULL_VALUE) {
        const std::string_view literal = buffer[start] == 't' ? "true" : buffer[start] == 'f' ? "false" : "null";
        return buffer.substr(start).starts_with(literal) && boundary(start + literal.size()) ? kind
                                                                                             : JsonKind::UNEXPECTED;
    }
    if (kind != JsonKind::NUMBER) {
        return kind;
    }
    std::size_t i = start;
    if (buffer[i] == '-') {
        ++i;
    }
    const auto digit = [buffer](std::size_t at) noexcept {
        return at < buffer.size() && buffer[at] >= '0' && buffer[at] <= '9';
    };
    if (!digit(i)) {
        return JsonKind::UNEXPECTED;
    }
    if (buffer[i] == '0') {
        ++i;
    } else {
        while (digit(i)) {
            ++i;
        }
    }
    if (i < buffer.size() && buffer[i] == '.') {
        if (!digit(++i)) {
            return JsonKind::UNEXPECTED;
        }
        while (digit(i)) {
            ++i;
        }
    }
    if (i < buffer.size() && (buffer[i] == 'e' || buffer[i] == 'E')) {
        ++i;
        if (i < buffer.size() && (buffer[i] == '+' || buffer[i] == '-')) {
            ++i;
        }
        if (!digit(i)) {
            return JsonKind::UNEXPECTED;
        }
        while (digit(i)) {
            ++i;
        }
    }
    return boundary(i) ? kind : JsonKind::UNEXPECTED;
}

/// The first token at or after @p offset: where it starts and what it is.
struct NextToken {
    std::size_t offset{NO_OFFSET};
    JsonKind kind{JsonKind::NONE};
};

[[nodiscard]] NextToken next_token(std::string_view buffer, std::size_t offset) noexcept {
    for (std::size_t i = std::min(offset, buffer.size()); i < buffer.size(); ++i) {
        if (is_space(buffer[i])) {
            continue;
        }
        return {.offset = i, .kind = value_kind(buffer, i)};
    }
    return {};
}

/// 1-based line and column of @p offset.
[[nodiscard]] std::pair<std::size_t, std::size_t> line_column(std::string_view buffer, std::size_t offset) noexcept {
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

[[nodiscard]] int hex_digit(char c) noexcept {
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

[[nodiscard]] bool parse_hex4(std::string_view text, std::size_t pos, std::uint32_t& out) noexcept {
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

/// Minimal RFC 8259 JSON string decoder for member keys so locator.cpp stays
/// independent of Glaze. Expects @p inner to be the text between quotes.
[[nodiscard]] bool decode_json_string(std::string_view inner, std::string& out) {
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

/// Scan a string locally without storing its value. Keys alone are decoded.
struct StringToken {
    std::size_t end{};  ///< closing quote, or buffer.size() for a truncated string
    bool malformed{false};
};

[[nodiscard]] StringToken scan_string(std::string_view buffer, std::size_t start, std::size_t limit) noexcept {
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

/// Rebuild only the prefix containing the failure. Each value, including every
/// scalar array element, enters the same state exactly once.
class PrefixScanner {
public:
    PrefixScanner(std::string_view buffer, std::size_t offset, ScanPolicy policy) noexcept
        : buffer_(buffer), limit_(std::min(offset, buffer.size())), report_(limit_), policy_(policy) {}

    [[nodiscard]] Site run() {
        std::size_t i = 0;
        bool stop = false;
        while (i < buffer_.size() && !stop) {
            if (is_space(buffer_[i])) {
                if (i >= limit_) {
                    break;
                }
                ++i;
                continue;
            }
            const char c = buffer_[i];
            const ScanState state = stack_.empty()
                                        ? (value_open_ == NO_OFFSET ? ScanState::VALUE : ScanState::SEPARATOR)
                                        : stack_.back().state;

            switch (state) {
                case ScanState::KEY:
                    if (scan_key(i, c, stop)) {
                        return std::move(site_);
                    }
                    break;
                case ScanState::COLON:
                    scan_colon(i, c, stop);
                    break;
                case ScanState::VALUE:
                    scan_value(i, c, stop);
                    break;
                case ScanState::SEPARATOR:
                    scan_separator(i, c, stop);
                    break;
            }
        }
        // Awaiting an array element when the scan stops: a separator here, or a
        // close after a consumed separator, is unconditional syntax damage (a
        // leading, double, or trailing comma). An offset on whitespace before a
        // real element still names that element; a cleanly closed empty array is fine.
        if (!stack_.empty() && stack_.back().container == ContainerKind::ARRAY &&
            stack_.back().state == ScanState::VALUE) {
            const auto token = next_token(buffer_, i);
            if (token.offset != NO_OFFSET) {
                const char found = buffer_[token.offset];
                if (found == ',' || found == '}' || (found == ']' && stack_.back().separator_seen)) {
                    note_missing_value(token.offset);
                } else if (found != ']') {
                    begin_value(token.offset);
                }
            }
        }
        capture();
        const auto [line, column] = line_column(buffer_, std::min(report_, buffer_.size()));
        site_.line = line;
        site_.column = column;
        return std::move(site_);
    }

private:
    void begin_value(const std::size_t at) {
        if (!stack_.empty()) {
            auto& parent = stack_.back();
            path_.resize(parent.path_size);
            if (parent.container == ContainerKind::ARRAY) {
                path_.push_back(PathComponent{.key = {}, .index = parent.index++, .is_index = true});
            } else {
                path_.push_back({.key = parent.key});
            }
            parent.state = ScanState::SEPARATOR;
            parent.value_complete = false;
        }
        value_open_ = at;
    }

    // The first unconditional syntax damage wins: a separator or a closing
    // bracket/brace where a value is required. Recorded whether the scan stops
    // at the offending token or the reader's offset lies beyond it.
    void note_missing_value(const std::size_t at) {
        if (site_.missing_value.container != JsonKind::NONE || stack_.empty()) {
            return;
        }
        const auto& frame = stack_.back();
        site_.missing_value.container = container_json_kind(frame.container);
        site_.missing_value.path = path_;
        site_.missing_value.path.resize(frame.path_size);
        if (frame.container == ContainerKind::OBJECT && !frame.key.empty()) {
            site_.missing_value.path.push_back({.key = frame.key});
        }
        site_.missing_value.found = buffer_[at];
        const auto [line, column] = line_column(buffer_, at);
        site_.missing_value.line = line;
        site_.missing_value.column = column;
    }

    void capture() {
        if (!stack_.empty() && stack_.back().state == ScanState::SEPARATOR && stack_.back().value_complete) {
            const auto& frame = stack_.back();
            const auto token = next_token(buffer_, limit_);
            const auto boundary = token.offset == NO_OFFSET ? buffer_.size() : token.offset;
            const char close = closing_delimiter(frame.container);
            if (boundary == buffer_.size() || (buffer_[boundary] != ',' && buffer_[boundary] != close)) {
                site_.after_value.kind = container_json_kind(frame.container);
                site_.after_value.path = path_;
                site_.after_value.path.resize(frame.path_size);
                const auto [line, column] = line_column(buffer_, boundary);
                site_.after_value.line = line;
                site_.after_value.column = column;
            }
        }
        if (!stack_.empty() &&
            (stack_.back().state == ScanState::COLON ||
             (stack_.back().container == ContainerKind::OBJECT && stack_.back().state == ScanState::VALUE))) {
            const auto& frame = stack_.back();
            site_.path = path_;
            site_.path.resize(frame.path_size);
            site_.parent_path = site_.path;
            site_.key = frame.key;
            site_.path.push_back({.key = frame.key});
            site_.at_key = frame.state == ScanState::COLON;
            if (site_.at_key) {
                report_ = frame.key_open;
            } else {
                const auto token = next_token(buffer_, limit_);
                report_ = token.offset == NO_OFFSET ? limit_ : token.offset;
                site_.kind = token.kind;
                // A separator or close right after ':' is a missing member value.
                if (token.offset != NO_OFFSET &&
                    (buffer_[token.offset] == ',' || buffer_[token.offset] == '}' || buffer_[token.offset] == ']')) {
                    note_missing_value(token.offset);
                }
            }
        } else {
            site_.path = path_;
            site_.parent_path = path_;
            site_.at_key = !stack_.empty() && stack_.back().state == ScanState::KEY;
            if (value_open_ != NO_OFFSET) {
                report_ = value_open_;
                site_.kind = value_kind(buffer_, value_open_);
                site_.malformed_scalar =
                    site_.kind == JsonKind::UNEXPECTED && classify(buffer_[value_open_]) != JsonKind::UNEXPECTED;
            }
        }
    }

    void consume_comma(const std::size_t at) {
        if (stack_.empty()) {
            return;
        }
        // A comma while awaiting a value (after ':' or a separator) is
        // stray, not an element boundary; some readers report past it.
        if (stack_.back().state == ScanState::VALUE) {
            note_missing_value(at);
        }
        auto& frame = stack_.back();
        path_.resize(frame.path_size);
        frame.state = frame.container == ContainerKind::OBJECT ? ScanState::KEY : ScanState::VALUE;
        frame.key.clear();
        frame.value_complete = false;
        frame.separator_seen = true;
        value_open_ = NO_OFFSET;
    }

    void consume_close(const char c, const std::size_t at) {
        if (stack_.empty()) {
            return;
        }
        const auto& frame = stack_.back();
        // A close while awaiting a value is premature; only '[' + ']' with
        // nothing consumed yet is the legal empty array.
        if (frame.state == ScanState::VALUE &&
            !(frame.container == ContainerKind::ARRAY && c == ']' && frame.index == 0 && !frame.separator_seen)) {
            note_missing_value(at);
        }
        const bool complete =
            c == closing_delimiter(frame.container) &&
            ((frame.state == ScanState::SEPARATOR && frame.value_complete) ||
             (frame.container == ContainerKind::ARRAY && frame.state == ScanState::VALUE && frame.index == 0 &&
              !frame.separator_seen) ||
             (frame.container == ContainerKind::OBJECT && frame.state == ScanState::KEY && frame.key.empty()));
        stack_.pop_back();
        if (!stack_.empty()) {
            stack_.back().value_complete = complete;
        }
        // Some typed readers report after closing the enclosing containers.
        // Retain the last leaf until the next key/value or separator starts.
    }

    /// Returns true if scanning finished early (error fell inside this key).
    [[nodiscard]] bool scan_key(std::size_t& i, const char c, bool& stop) {
        assert(!stack_.empty() && stack_.back().container == ContainerKind::OBJECT);
        if (c == '"') {
            // Unknown-key offsets may be inside the key or just after its quote.
            // Reading its end and following colon is the only required lookahead.
            const auto token = scan_string(buffer_, i, buffer_.size());
            auto& frame = stack_.back();
            frame.key_open = i;
            const auto inner = buffer_.substr(i + 1, token.end - i - 1);
            if (token.malformed || token.end >= buffer_.size() || !decode_json_string(inner, frame.key)) {
                frame.key.assign(inner);
            }
            frame.state = ScanState::COLON;
            value_open_ = NO_OFFSET;
            if (limit_ <= token.end || (policy_.key_offset_after_quote && limit_ <= token.end + 1)) {
                capture();
                site_.malformed_string = token.malformed;
                const auto [line, column] = line_column(buffer_, report_);
                site_.line = line;
                site_.column = column;
                return true;
            }
            i = token.end < buffer_.size() ? token.end + 1 : token.end;
            return false;
        }
        if (i >= limit_) {
            stop = true;
            return false;
        }
        if (c == ',') {
            consume_comma(i);
        } else if (c == '}' || c == ']') {
            consume_close(c, i);
        }
        ++i;
        return false;
    }

    void scan_colon(std::size_t& i, const char c, bool& stop) {
        if (i >= limit_) {
            stop = true;
            return;
        }
        if (c == ':') {
            stack_.back().state = ScanState::VALUE;
        } else if (c == ',') {
            consume_comma(i);
        } else if (c == '}' || c == ']') {
            consume_close(c, i);
        }
        ++i;
    }

    void scan_value(std::size_t& i, const char c, bool& stop) {
        // A stray separator starts no value; handle it below.
        if (c == ']' || c == '}' || c == ',') {
            if (i >= limit_) {
                stop = true;
                return;
            }
            if (c == ',') {
                consume_comma(i);
            } else {
                consume_close(c, i);
            }
            ++i;
            return;
        }
        begin_value(i);
        if (i >= limit_ && !(c == '"' && policy_.inspect_complete_string)) {
            stop = true;
            return;
        }
        if (c == '{' || c == '[') {
            const ContainerKind kind = c == '{' ? ContainerKind::OBJECT : ContainerKind::ARRAY;
            stack_.push_back(Frame{.container = kind,
                                   .path_size = path_.size(),
                                   .index = 0,
                                   .state = kind == ContainerKind::OBJECT ? ScanState::KEY : ScanState::VALUE,
                                   .key = {},
                                   .key_open = 0});
            value_open_ = NO_OFFSET;
            ++i;
            return;
        }
        if (c == '"') {
            // Enum readers may reject a truncated/escaped string as an enum;
            // inspect only that token, never the rest of the document.
            const auto token = scan_string(buffer_, i, policy_.inspect_complete_string ? buffer_.size() : limit_);
            site_.malformed_string = token.malformed;
            if (limit_ <= token.end) {
                stop = true;
                return;
            }
            if (!stack_.empty()) {
                stack_.back().value_complete = !token.malformed;
            }
            i = token.end + 1;
            return;
        }
        const auto start = i;
        ++i;
        while (i < buffer_.size() && i < limit_ && !is_space(buffer_[i]) && buffer_[i] != ',' && buffer_[i] != ']' &&
               buffer_[i] != '}') {
            ++i;
        }
        if (!stack_.empty()) {
            const bool at_boundary = i == buffer_.size() || is_space(buffer_[i]) || buffer_[i] == ',' ||
                                     buffer_[i] == ']' || buffer_[i] == '}';
            stack_.back().value_complete = at_boundary && value_kind(buffer_, start) != JsonKind::UNEXPECTED;
        }
    }

    void scan_separator(std::size_t& i, const char c, bool& stop) {
        if (i >= limit_) {
            stop = true;
            return;
        }
        if (c == ',') {
            consume_comma(i);
        } else if (c == '}' || c == ']') {
            consume_close(c, i);
        }
        ++i;
    }

    std::string_view buffer_;
    std::size_t limit_;
    std::size_t report_;
    ScanPolicy policy_;
    Site site_;
    std::vector<Frame> stack_;
    std::vector<PathComponent> path_;
    std::size_t value_open_{NO_OFFSET};
};

}  // namespace

ScanPolicy scan_policy(const ParseFailure& failure) noexcept {
    return {.key_offset_after_quote = failure.kind == ErrorKind::UNKNOWN_KEY,
            .inspect_complete_string = failure.kind == ErrorKind::ENUM};
}

Site locate(std::string_view buffer, std::size_t offset, ScanPolicy policy) {
    PrefixScanner scanner{buffer, offset, policy};
    return scanner.run();
}

}  // namespace Config::Diagnostic
