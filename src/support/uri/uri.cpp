#include "uri.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <yaddnsc/util/string_util.hpp>
#include <yaddnsc/util/url_decode.hpp>

#include "support/ip_literal.h"

namespace support {
namespace {
/// Known scheme-to-default-port mappings.
///
/// A constant-initialized array, not a namespace-scope std::unordered_map:
/// a non-trivial namespace-scope object is initialized in link order, so any
/// translation unit whose own static initialization calls Uri::parse() could
/// reach this table before it was built and hash into an empty bucket array.
/// The array is a constant expression, so it is live before any dynamic
/// initializer runs, and three entries do not earn a hash table.
struct KnownPort {
    std::string_view scheme;
    int port;
};

constexpr std::array KNOWN_PORTS = {
    KnownPort{"http", 80},
    KnownPort{"https", 443},
    KnownPort{"tls", 853},
    KnownPort{"quic", 853},
};

constexpr std::string_view DEFAULT_PATH = "/";

[[nodiscard]] int lookup_default_port(std::string_view scheme) noexcept {
    const auto it = std::ranges::find(KNOWN_PORTS, scheme, &KnownPort::scheme);
    return it != KNOWN_PORTS.end() ? it->port : 0;
}

[[nodiscard]] bool is_default_port(std::string_view scheme, int port) noexcept {
    const auto it = std::ranges::find(KNOWN_PORTS, scheme, &KnownPort::scheme);
    return it != KNOWN_PORTS.end() && it->port == port;
}

[[nodiscard]] bool is_ascii_alpha(char c) noexcept {
    auto const uc = static_cast<unsigned char>(c);
    return (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z');
}

[[nodiscard]] bool is_ascii_digit(char c) noexcept {
    auto const uc = static_cast<unsigned char>(c);
    return uc >= '0' && uc <= '9';
}

/// RFC 3986 §3.1: scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ).
[[nodiscard]] bool is_valid_scheme(std::string_view s) noexcept {
    if (s.empty() || !is_ascii_alpha(s.front()))
        return false;
    return std::all_of(s.begin() + 1, s.end(), [](char c) {
        return is_ascii_alpha(c) || is_ascii_digit(c) || c == '+' || c == '-' || c == '.';
    });
}

/// Bytes that may never appear raw in a URI: ASCII controls, space, DEL.
/// Bytes ≥ 0x80 are tolerated (IRI convention; curl accepts them too).
[[nodiscard]] bool has_invalid_character(std::string_view s) noexcept {
    return std::ranges::any_of(s, [](char c) {
        auto const uc = static_cast<unsigned char>(c);
        return uc <= 0x20 || uc == 0x7F;
    });
}

/// Parse a port substring into port_out.  An empty port is legal per
/// RFC 3986 (port = *DIGIT) and leaves port_out untouched.  Non-digit
/// characters and out-of-range values are hard errors: silently dropping or
/// truncating a port previously connected callers to the wrong endpoint.
[[nodiscard]] std::expected<void, UriError> parse_port(std::string_view port_str,
                                                       std::optional<std::uint16_t>& port_out) {
    if (port_str.empty())
        return {};
    if (!std::ranges::all_of(port_str, is_ascii_digit))
        return std::unexpected(UriError::PORT_NOT_NUMERIC);
    int v{};
    // All digits were pre-checked, so the only possible failure is overflow.
    if (auto [p, ec] = std::from_chars(port_str.data(), port_str.data() + port_str.size(), v);
        ec != std::errc{} || v > 65535)
        return std::unexpected(UriError::PORT_OUT_OF_RANGE);
    port_out.emplace(static_cast<std::uint16_t>(v));
    return {};
}

/// Lowercase a range of characters in-place within a string.
void lowercase_range(std::string& s, std::size_t pos, std::size_t len) noexcept {
    if (len == 0)
        return;
    const auto offset = static_cast<std::ptrdiff_t>(pos);
    std::span window{s.begin() + offset, len};
    yaddnsc::util::to_lower(window);
}

/// RFC 3986 §5.2.4: move segments verbatim so empty segments and escapes survive.
[[nodiscard]] std::string remove_dot_segments(std::string_view input) {
    std::string output;
    while (!input.empty()) {
        if (input.starts_with("../")) {
            input.remove_prefix(3);
        } else if (input.starts_with("./")) {
            input.remove_prefix(2);
        } else if (input.starts_with("/./") || input == "/.") {
            input = input == "/." ? "/" : input.substr(2);
        } else if (input.starts_with("/../") || input == "/..") {
            input = input == "/.." ? "/" : input.substr(3);
            const auto slash = output.rfind('/');
            output.resize(slash == std::string::npos ? 0 : slash);
        } else if (input == "." || input == "..") {
            input = {};
        } else {
            const auto slash = input.find('/', input.starts_with('/') ? 1 : 0);
            const auto count = slash == std::string_view::npos ? input.size() : slash;
            output.append(input.substr(0, count));
            input.remove_prefix(count);
        }
    }
    return output;
}

}  // namespace

std::string_view error_message(const UriError err) noexcept {
    switch (err) {
        case UriError::INVALID_BASE_URI:
            return "resolution base requires a scheme and host";
        case UriError::UNSUPPORTED_REFERENCE:
            return "resolution requires an authority-based hierarchical URI";
        case UriError::INVALID_CHARACTER:
            return "input contains a space, control character, or DEL";
        case UriError::INVALID_SCHEME:
            return "invalid scheme (must be ALPHA, then ALPHA/DIGIT/'+','-','.')";
        case UriError::EMPTY_HOST:
            return "authority present but host is empty";
        case UriError::UNCLOSED_IPV6_BRACKET:
            return "unclosed IPv6 literal bracket";
        case UriError::INVALID_IPV6_LITERAL:
            return "bracketed host is not a valid IPv6 address";
        case UriError::IPV6_TRAILING_GARBAGE:
            return "unexpected characters after ']' (expected ':port' or end of authority)";
        case UriError::PORT_NOT_NUMERIC:
            return "port contains non-digit characters";
        case UriError::PORT_OUT_OF_RANGE:
            return "port out of range (must be 0-65535)";
    }
    return "unknown URI error";
}

// ---------------------------------------------------------------------------
// Parse
// ---------------------------------------------------------------------------

std::expected<Uri, UriError> Uri::parse(std::string_view uri) {
    auto result = parse_impl(uri);
    if (result && result->is_ipv6_) {
        // The RFC 3986 IP-literal spelling of an IPv6 host is not present
        // verbatim in the raw text for a bare authority, so it is built once
        // here. Precomputing it keeps get_host_literal() allocation-free and
        // free of lazily mutated state.
        std::string literal;
        literal.reserve(result->host_.len + 2);
        literal.push_back('[');
        literal.append(result->view(result->host_));
        literal.push_back(']');
        result->host_bracketed_ = std::move(literal);
    }
    return result;
}

bool Uri::has_query() const noexcept {
    return query_string_.pos != 0;
}

std::expected<Uri, UriError> Uri::resolve(std::string_view reference) const {
    if (get_schema().empty() || get_host().empty()) {
        return std::unexpected(UriError::INVALID_BASE_URI);
    }
    if (has_invalid_character(reference)) {
        return std::unexpected(UriError::INVALID_CHARACTER);
    }
    reference = reference.substr(0, reference.find('#'));
    const auto colon = reference.find(':');
    const bool has_scheme =
        colon != std::string_view::npos && reference.substr(0, colon).find_first_of("/?") == std::string_view::npos;
    if (has_scheme && !is_valid_scheme(reference.substr(0, colon))) {
        return std::unexpected(UriError::INVALID_SCHEME);
    }
    if (has_scheme && !reference.substr(colon + 1).starts_with("//")) {
        return std::unexpected(UriError::UNSUPPORTED_REFERENCE);
    }

    // Absolute and network-path references replace authority; relative references
    // retain the original authority spelling, including an explicitly zero port.
    std::string absolute;
    if (has_scheme) {
        absolute = reference;
    } else if (reference.starts_with("//")) {
        absolute = get_schema();
        absolute += ':';
        absolute += reference;
    }
    if (has_scheme || reference.starts_with("//")) {
        auto parsed = parse(absolute);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        const auto normalized_path = remove_dot_segments(parsed->get_path());
        if (!parsed->path_.empty() && normalized_path == parsed->get_path()) {
            return parsed;
        }
        const auto authority_end = absolute.find_first_of("/?#", absolute.find("://") + 3);
        absolute.resize(authority_end == std::string::npos ? absolute.size() : authority_end);
        absolute += normalized_path;
        if (parsed->has_query()) {
            absolute += '?';
            absolute += parsed->get_query_string();
        }
    } else {
        const auto authority_end = raw_uri_.find_first_of("/?#", get_schema().size() + 3);
        absolute = raw_uri_.substr(0, authority_end);
        const auto query = reference.find('?');
        const auto path = reference.substr(0, query);
        if (path.empty()) {
            absolute += get_path();
        } else if (path.starts_with('/')) {
            absolute += remove_dot_segments(path);
        } else {
            std::string merged{get_path()};
            merged.resize(merged.rfind('/') + 1);
            merged += path;
            absolute += remove_dot_segments(merged);
        }
        if (query != std::string_view::npos) {
            absolute += reference.substr(query);
        } else if (path.empty() && has_query()) {
            absolute += '?';
            absolute += get_query_string();
        }
    }
    return parse(absolute);
}

std::expected<Uri, UriError> Uri::parse_impl(std::string_view uri) {
    Uri result{};

    if (uri.empty()) {
        return result;
    }

    // Bytes that may never appear raw in any URI component.
    if (has_invalid_character(uri)) {
        return std::unexpected(UriError::INVALID_CHARACTER);
    }

    // raw_uri_ is the sole string owner — all slices point into it.
    result.raw_uri_ = uri;

    // -------- strip fragment (#...) ---------------------------------------
    // Fragment is always the very last component per RFC 3986.
    std::size_t frag_pos = std::string_view::npos;
    if (auto const p = uri.find('#'); p != std::string_view::npos) {
        frag_pos = p;
    }

    std::string_view const u = (frag_pos != std::string_view::npos) ? uri.substr(0, frag_pos) : uri;

    // -------- scheme detection --------------------------------------------
    // Look for "://".  If found and there is at least one character before
    // it, treat the part before "://" as a scheme name.
    bool has_scheme = false;
    std::size_t authority_start = 0;  // offset where authority begins

    auto const hier_delim = u.find("://");
    if (hier_delim != std::string_view::npos && hier_delim > 0) {
        // "://" can never appear in a hostname:port authority, so a prefix
        // that is not a valid scheme is malformed input, not a bare host.
        if (!is_valid_scheme(u.substr(0, hier_delim))) {
            return std::unexpected(UriError::INVALID_SCHEME);
        }
        has_scheme = true;

        result.schema_.assign(0, hier_delim);
        // scheme is case-insensitive → lowercase in-place within raw_uri_
        lowercase_range(result.raw_uri_, 0, hier_delim);

        authority_start = hier_delim + 3;  // skip "://"
    }

    // -------- locate path & query boundaries ------------------------------
    auto const query_pos = u.find('?', authority_start);
    auto const path_pos = u.find('/', authority_start);

    // -------- path-only inputs (no authority) -----------------------------
    // Relative/absolute paths with no scheme and no host.
    if (!has_scheme && (u.starts_with('/') || u.starts_with('.'))) {
        // The query is still a separate component in a path-only reference.
        if (auto const q = u.find('?'); q != std::string_view::npos) {
            result.path_.assign(0, q);
            result.query_string_.assign(q + 1, u.size() - q - 1);
        } else {
            result.path_.assign(0, u.size());
        }
        return result;
    }

    // -------- extract authority -------------------------------------------
    // Authority runs from authority_start up to the earliest structural
    // delimiter (path, query, or end-of-string).
    auto authority_end = u.size();
    if (path_pos != std::string_view::npos) {
        authority_end = (std::min) (authority_end, path_pos);
    }
    if (query_pos != std::string_view::npos) {
        authority_end = (std::min) (authority_end, query_pos);
    }

    auto const auth_view = u.substr(authority_start, authority_end - authority_start);
    if (auto authority = parse_authority(auth_view, result.host_, result.port_, result.is_ipv6_, authority_start);
        !authority) {
        return std::unexpected(authority.error());
    }

    // host is case-insensitive per RFC 3986 §3.2.2 → lowercase in-place
    if (!result.host_.empty()) {
        lowercase_range(result.raw_uri_, result.host_.pos, result.host_.len);
    }

    // -------- empty host ---------------------------------------------------
    // The authority was present but yielded no host. With a scheme that is
    // always a mistake ("http://", "http:///path"); without one it rejects
    // the bare ":port" form. Checked before the default-port fallback below
    // engages port_, so port_.has_value() here means "explicitly parsed".
    if (result.host_.empty() && (has_scheme || result.port_.has_value())) {
        return std::unexpected(UriError::EMPTY_HOST);
    }

    // -------- path --------------------------------------------------------
    if (path_pos != std::string_view::npos && (query_pos == std::string_view::npos || path_pos < query_pos)) {
        // Path runs from the first '/' up to (but not including) '?'.
        auto const path_end = (query_pos != std::string_view::npos) ? query_pos : u.size();
        result.path_.assign(path_pos, path_end - path_pos);
    }

    // -------- query string ------------------------------------------------
    if (query_pos != std::string_view::npos) {
        result.query_string_.assign(query_pos + 1, u.size() - query_pos - 1);
    }

    // -------- default path ------------------------------------------------
    // An empty path with an explicit authority (scheme + host) defaults to "/"
    // per RFC 3986 §3.3.  This is handled by get_path() to avoid storing a
    // sentinel slice for the common case.

    return result;
}

// ---------------------------------------------------------------------------
// parse_authority
// ---------------------------------------------------------------------------

std::expected<void, UriError> Uri::parse_authority(std::string_view auth, Slice& host_out,
                                                   std::optional<std::uint16_t>& port_out, bool& is_ipv6_out,
                                                   std::size_t auth_raw_offset) {
    if (auth.empty()) {
        return {};
    }

    if (auth.starts_with('[')) {
        auto const closing = auth.find(']');
        if (closing == std::string_view::npos) {
            return std::unexpected(UriError::UNCLOSED_IPV6_BRACKET);
        }

        // IPvFuture and zone IDs (RFC 6874) are not supported — no use case
        // in this project.
        if (!support::ip_literal::parse_ipv6(auth.substr(1, closing - 1))) {
            return std::unexpected(UriError::INVALID_IPV6_LITERAL);
        }

        host_out.assign(auth_raw_offset + 1, closing - 1);
        is_ipv6_out = true;

        if (closing + 1 == auth.size()) {
            return {};
        }
        if (auth[closing + 1] != ':') {
            return std::unexpected(UriError::IPV6_TRAILING_GARBAGE);
        }
        return parse_port(auth.substr(closing + 2), port_out);
    }

    // Bare IPv6 (e.g. ::1, 2001:db8::1)
    // Only attempt IPv6 literal parsing when auth contains ':' — plain
    // hostnames and IPv4 addresses never have one.
    if (auth.contains(':') && support::ip_literal::parse_ipv6(auth)) {
        host_out.assign(auth_raw_offset, auth.size());
        is_ipv6_out = true;
        return {};
    }

    // Possibly host:port  (exactly one colon)
    auto const colon = auth.rfind(':');
    if (colon != std::string_view::npos) {
        host_out.assign(auth_raw_offset, colon);
        return parse_port(auth.substr(colon + 1), port_out);
    }

    host_out.assign(auth_raw_offset, auth.size());
    return {};
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

int Uri::default_port_for(std::string_view scheme) noexcept {
    return lookup_default_port(scheme);
}

// ---------------------------------------------------------------------------
// Accessors
// ---------------------------------------------------------------------------

std::string_view Uri::get_schema() const noexcept {
    return view(schema_);
}

std::string_view Uri::get_host() const noexcept {
    return view(host_);
}

std::string_view Uri::get_host_literal() const noexcept {
    if (!is_ipv6_) {
        return view(host_);
    }
    return host_bracketed_;
}

int Uri::get_port() const noexcept {
    if (port_.has_value()) {
        return static_cast<int>(*port_);
    }
    return schema_.empty() ? 0 : default_port_for(view(schema_));
}

std::string_view Uri::get_path() const noexcept {
    if (path_.empty()) {
        // Default "/" for scheme URIs with no explicit path (RFC 3986 §3.3).
        return schema_.empty() ? std::string_view{} : DEFAULT_PATH;
    }
    return view(path_);
}

std::string_view Uri::get_query_string() const noexcept {
    return view(query_string_);
}

std::string Uri::target() const {
    const auto path = get_path();
    const std::string_view base = path.empty() ? std::string_view{"/"} : path;
    if (!has_query()) {
        return std::string{base};
    }
    const auto query = get_query_string();
    std::string out;
    out.reserve(base.size() + 1 + query.size());
    out.append(base);
    out.push_back('?');
    out.append(query);
    return out;
}

std::string_view Uri::get_raw_uri() const noexcept {
    return raw_uri_;
}

std::string Uri::get_origin() const {
    auto const schema_view = view(schema_);
    auto const host_view = get_host_literal();

    const bool include_port =
        port_.has_value() &&
        (schema_view.empty() ? *port_ != 0 : !is_default_port(schema_view, static_cast<int>(*port_)));

    std::array<char, 8> port_buf{};
    std::string_view port_view;
    if (include_port) {
        const auto [ptr, ec] = std::to_chars(port_buf.data(), port_buf.data() + port_buf.size(), *port_);
        if (ec == std::errc{}) {
            port_view = std::string_view{port_buf.data(), static_cast<std::size_t>(ptr - port_buf.data())};
        }
    }

    const std::size_t total = (schema_view.empty() ? 0 : schema_view.size() + 3) + host_view.size() +
                              (port_view.empty() ? 0 : 1 + port_view.size());
    std::string out;
    out.reserve(total);
    if (!schema_view.empty()) {
        out.append(schema_view);
        out.append("://");
    }
    out.append(host_view);
    if (!port_view.empty()) {
        out.push_back(':');
        out.append(port_view);
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> Uri::get_query_params(bool plus_to_space) const {
    std::vector<std::pair<std::string, std::string>> params;

    if (query_string_.empty()) {
        return params;
    }

    auto const qs = view(query_string_);

    std::size_t start = 0;
    while (start < qs.size()) {
        // Find the next '&' separator
        auto const end = qs.find('&', start);
        auto const segment = (end == std::string_view::npos) ? qs.substr(start) : qs.substr(start, end - start);

        // Skip empty segments (e.g. from "&&" or trailing "&")
        if (!segment.empty()) {
            auto const eq_pos = segment.find('=');
            std::string_view key_view;
            std::string_view value_view;

            if (eq_pos == std::string_view::npos) {
                // No '=' – whole segment is the key, value is empty
                key_view = segment;
            } else {
                key_view = segment.substr(0, eq_pos);
                value_view = segment.substr(eq_pos + 1);
            }

            auto decode_query = [plus_to_space](std::string_view s) -> std::string {
                // '+' -> space must happen on the raw segment, before
                // percent-decoding — otherwise "%2B" (an encoded literal
                // '+') would be wrongly turned into a space.
                if (!plus_to_space || !s.contains('+')) {
                    return yaddnsc::util::url_decode(s);
                }
                std::string raw{s};
                std::ranges::replace(raw, '+', ' ');
                return yaddnsc::util::url_decode(raw);
            };

            params.emplace_back(decode_query(key_view), decode_query(value_view));
        }

        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }

    return params;
}

std::string make_absolute_url(const std::string_view scheme, const std::string_view host, const std::uint16_t port,
                              const std::string_view target) {
    const bool ipv6 = host.contains(':');
    std::array<char, 8> port_buf{};
    const auto [ptr, ec] = std::to_chars(port_buf.data(), port_buf.data() + port_buf.size(), port);
    const std::string_view port_view =
        ec == std::errc{} ? std::string_view{port_buf.data(), static_cast<std::size_t>(ptr - port_buf.data())}
                          : std::string_view{};
    const std::size_t total =
        scheme.size() + 3 + (ipv6 ? host.size() + 2 : host.size()) + 1 + port_view.size() + target.size();
    std::string out;
    out.reserve(total);
    out.append(scheme);
    out.append("://");
    if (ipv6) {
        out.push_back('[');
    }
    out.append(host);
    if (ipv6) {
        out.push_back(']');
    }
    out.push_back(':');
    out.append(port_view);
    out.append(target);
    return out;
}

}  // namespace support
