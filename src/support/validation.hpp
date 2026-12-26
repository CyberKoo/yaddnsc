#ifndef YADDNSC_SUPPORT_VALIDATION_HPP
#define YADDNSC_SUPPORT_VALIDATION_HPP

#include <cstddef>
#include <string_view>

namespace support {
/// Maximum length of a fully qualified domain name (RFC 1035).
static constexpr int DOMAIN_NAME_MAX_LEN = 253;

namespace detail {

[[nodiscard]] constexpr bool is_ascii_alpha(const char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

[[nodiscard]] constexpr bool is_ascii_alnum(const char ch) noexcept {
    return is_ascii_alpha(ch) || (ch >= '0' && ch <= '9');
}

[[nodiscard]] constexpr bool is_valid_label_body(const std::string_view label, const std::size_t max_len) noexcept {
    if (label.empty() || label.size() > max_len) {
        return false;
    }
    if (!is_ascii_alnum(label.front()) || !is_ascii_alnum(label.back())) {
        return false;
    }
    for (const char ch : label) {
        if (!is_ascii_alnum(ch) && ch != '-') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool starts_with_xn_prefix(const std::string_view label) noexcept {
    return label.size() > 4 && (label[0] == 'x' || label[0] == 'X') && (label[1] == 'n' || label[1] == 'N') &&
           label[2] == '-' && label[3] == '-';
}

[[nodiscard]] constexpr bool is_valid_tld(const std::string_view label) noexcept {
    constexpr std::size_t MAX_LABEL_LEN = 63;
    if (label.size() < 2 || label.size() > MAX_LABEL_LEN) {
        return false;
    }
    if (starts_with_xn_prefix(label)) {
        return is_valid_label_body(label.substr(4), MAX_LABEL_LEN - 4);
    }
    for (const char ch : label) {
        if (!is_ascii_alpha(ch)) {
            return false;
        }
    }
    return true;
}

}  // namespace detail

/// Check whether a string is a valid fully-qualified domain name.
///
/// Validates against RFC 1035 / RFC 1123 rules:
///   - Each label is 1–63 characters long.
///   - Labels consist of letters (case-insensitive), digits, and hyphens.
///   - A label must not start or end with a hyphen.
///   - At least one dot is required (rejects bare hostnames).
///   - An optional trailing dot is permitted (fully-qualified form).
///   - The final label (TLD) must be at least 2 alphabetic characters,
///     or a valid punycode label (xn--...).
///   - Total encoded length must not exceed 253 characters.
///
/// @param domain  The domain name string to validate.
/// @return        true if the domain name is syntactically valid.
[[nodiscard]] constexpr bool is_valid_domain(std::string_view domain) noexcept {
    constexpr std::size_t MAX_LABEL_LEN = 63;
    if (domain.empty() || domain.size() > static_cast<std::size_t>(DOMAIN_NAME_MAX_LEN)) {
        return false;
    }
    if (domain.back() == '.') {
        domain.remove_suffix(1);
    }
    std::size_t pos = 0;
    std::size_t label_count = 0;
    while (pos < domain.size()) {
        const auto dot = domain.find('.', pos);
        if (dot == std::string_view::npos) {
            const auto tld = domain.substr(pos);
            return label_count >= 1 && detail::is_valid_tld(tld);
        }
        const auto label = domain.substr(pos, dot - pos);
        if (!detail::is_valid_label_body(label, MAX_LABEL_LEN)) {
            return false;
        }
        ++label_count;
        pos = dot + 1;
        if (pos == domain.size()) {
            // Two trailing dots (the first was stripped above).
            return false;
        }
    }
    return false;
}
}  // namespace support

#endif  // YADDNSC_SUPPORT_VALIDATION_HPP
