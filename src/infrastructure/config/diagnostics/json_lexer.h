//
// config/diagnostics — RFC 8259 JSON lexical primitives for prefix location.
//
// Kept independent of Glaze so parse diagnostics never depend on parser internals.
//

#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_JSON_LEXER_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_JSON_LEXER_H

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "infrastructure/config/diagnostics/locator.h"

namespace config::diagnostic::detail {

inline constexpr std::size_t NO_OFFSET = static_cast<std::size_t>(-1);

/// The first token at or after an offset: where it starts and what it is.
struct NextToken {
    std::size_t offset{NO_OFFSET};
    JsonKind kind{JsonKind::NONE};
};

/// Result of scanning a JSON string locally without storing its value.
struct StringToken {
    std::size_t end{};  ///< closing quote, or buffer.size() for a truncated string
    bool malformed{false};
};

[[nodiscard]] bool is_space(char c) noexcept;

/// JSON kind named by a single leading character.
[[nodiscard]] JsonKind classify(char c) noexcept;

/// Recognize a local scalar token at @p start (not full document validity).
[[nodiscard]] JsonKind value_kind(std::string_view buffer, std::size_t start) noexcept;

/// Find the first non-whitespace token at or after @p offset.
[[nodiscard]] NextToken next_token(std::string_view buffer, std::size_t offset) noexcept;

/// 1-based line and column of @p offset.
[[nodiscard]] std::pair<std::size_t, std::size_t> line_column(std::string_view buffer, std::size_t offset) noexcept;

/// Decode RFC 8259 JSON string escapes for member keys.
/// Expects @p inner to be the text between quotes.
[[nodiscard]] bool decode_json_string(std::string_view inner, std::string& out);

/// Scan a JSON string starting at @p start up to @p limit without storing its value.
[[nodiscard]] StringToken scan_string(std::string_view buffer, std::size_t start, std::size_t limit) noexcept;

}  // namespace config::diagnostic::detail

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_JSON_LEXER_H
