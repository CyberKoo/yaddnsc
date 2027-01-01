#ifndef YADDNSC_SUPPORT_REDACT_HPP
#define YADDNSC_SUPPORT_REDACT_HPP

/// Host-side redaction for log output and diagnostics: address fields
/// (resolver servers, ip_source_param) are plain strings that may embed
/// credentials. The driver-plugin counterpart lives in
/// <yaddnsc/sdk/redact.hpp>.

#include <string>
#include <string_view>

namespace support {

/// Replace URI userinfo ("scheme://user:pass@host/...") with "***".
///
/// Uses the rightmost '@' inside the authority segment (RFC 3986 §3.2) so a
/// password containing '@' never leaks its suffix.
inline void redact_uri_credentials(std::string& text) {
    const auto scheme_end = text.find("://");
    if (scheme_end == std::string::npos) {
        return;
    }
    const auto authority_start = scheme_end + 3;
    const auto authority_end = text.find_first_of("/?#", authority_start);
    const auto authority_len =
        authority_end == std::string::npos ? text.size() - authority_start : authority_end - authority_start;
    const auto rel_at = std::string_view(text).substr(authority_start, authority_len).rfind('@');
    if (rel_at != std::string_view::npos) {
        text.replace(authority_start, rel_at, "***");
    }
}

/// The redacted copy, for log sites that format an address inline.
[[nodiscard]] inline std::string redacted_uri_credentials(std::string text) {
    redact_uri_credentials(text);
    return text;
}

/// A request URL or target with its query string removed.
///
/// A query string carries provider credentials (API keys, access tokens), so
/// diagnostics and log lines name the server by its path alone.
/// Lifetime: the returned view borrows @p url.
[[nodiscard]] constexpr std::string_view redacted_url(const std::string_view url) noexcept {
    return url.substr(0, url.find('?'));
}

}  // namespace support

#endif  // YADDNSC_SUPPORT_REDACT_HPP
