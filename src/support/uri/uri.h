#ifndef YADDNSC_SUPPORT_URI_URI_H
#define YADDNSC_SUPPORT_URI_URI_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace support {

/// Error conditions reported by Uri parsing and reference resolution.
enum class UriError {
    INVALID_BASE_URI,       ///< resolution requires a scheme and non-empty authority
    UNSUPPORTED_REFERENCE,  ///< resolution only supports scheme://authority hierarchical URIs
    INVALID_CHARACTER,      ///< space, control character, or DEL in the input
    INVALID_SCHEME,         ///< scheme violates RFC 3986 §3.1 (ALPHA, then ALPHA/DIGIT/'+'/'-'/'.')
    EMPTY_HOST,             ///< authority present but host empty (scheme given, or ":port" form)
    UNCLOSED_IPV6_BRACKET,  ///< '[' without a matching ']'
    INVALID_IPV6_LITERAL,   ///< bracketed host is not a valid IPv6 address (IPvFuture/zone IDs unsupported)
    IPV6_TRAILING_GARBAGE,  ///< characters other than ":port" after ']'
    PORT_NOT_NUMERIC,       ///< port contains non-digit characters
    PORT_OUT_OF_RANGE,      ///< numeric port outside 0-65535
};

/// Human-readable description of a UriError, for diagnostics.
[[nodiscard]] std::string_view error_message(UriError err) noexcept;

/// A lenient-by-design URI parser and builder for http(s)-style URIs,
/// modelled on RFC 3986.
///
/// Parses a URI string into its components (scheme, host, port, path,
/// query string) and provides helpers for percent-encoding/decoding,
/// origin computation, and query-string parameter extraction.
///
/// Strictness: structurally malformed input is rejected with a UriError —
/// invalid scheme syntax, spaces/control characters, an empty host, malformed
/// IPv6 literals, and non-numeric or out-of-range ports.  By design it stays
/// lenient about: empty input (yields an all-empty Uri), a trailing colon
/// with an empty port, bare (unbracketed) IPv6 hosts, and UTF-8 bytes ≥ 0x80.
/// parse() does not support userinfo or network-path references ("//host").
/// resolve() supports network-path references relative to an absolute base.
///
/// Memory model: raw_uri_ owns the URI text and every string-like field is a
/// Slice offset into it.  host_bracketed_ additionally owns the "[host]"
/// spelling of an IPv6 host, which a bare IPv6 authority does not spell that
/// way in the raw text.  getters return string_views pointing into those
/// buffers — they are valid for the lifetime of the Uri object.
class Uri {
public:
    /// Parse a URI from its string representation.
    /// @param uri  The URI string to parse (e.g. "https://example.com:8080/path?q=1#frag").
    ///             The fragment component, if present, is ignored.
    /// @return     A fully populated Uri instance, or a UriError when the input
    ///             is malformed: invalid scheme syntax, space/control characters,
    ///             empty host, unclosed or invalid IPv6 literal, garbage after ']',
    ///             or a non-numeric / out-of-range port. Malformed input is a
    ///             caller-recoverable condition, so it is reported as a value,
    ///             never thrown.
    [[nodiscard]] static std::expected<Uri, UriError> parse(std::string_view uri);

    /// Resolve a reference against this absolute, authority-based URI using RFC 3986 §5.2.
    /// Supports absolute scheme://host URIs, //host references, absolute/relative paths,
    /// query-only, fragment-only and empty references. Removes dot segments without
    /// decoding percent escapes or collapsing repeated slashes. Fragments are discarded.
    /// Empty references inherit the base path/query; an explicit empty query replaces it.
    /// The result owns its storage. Input is not trimmed and follows parse() validation.
    /// Returns INVALID_BASE_URI for a base without scheme/host, UNSUPPORTED_REFERENCE
    /// for non-authority scheme forms, or the corresponding parse error otherwise.
    /// The Uri holds no lazily mutated state, so this method may run concurrently
    /// with the other accessors.
    [[nodiscard]] std::expected<Uri, UriError> resolve(std::string_view reference) const;

    /// Whether a query delimiter is present, including an explicitly empty query.
    [[nodiscard]] bool has_query() const noexcept;

    /// Return the scheme component.
    /// e.g. for "https://example.com/path" -> "https"
    /// @return The URI scheme, or empty string if not present.
    [[nodiscard]] std::string_view get_schema() const noexcept;

    /// Return the host component (without brackets for IPv6).
    /// e.g. for "https://example.com/path" -> "example.com"
    ///      for "https://[::1]:8080/path"  -> "::1"
    /// @return The host string, or empty string if not present.
    [[nodiscard]] std::string_view get_host() const noexcept;

    /// Return the host as an RFC 3986 IP-literal.
    /// IPv6 addresses are wrapped in `[]`; IPv4 and hostnames are unchanged.
    /// e.g. for "https://[::1]:8080/path" -> "[::1]"
    ///      for "https://example.com/path" -> "example.com"
    /// @return The host in RFC 3986 IP-literal form.
    /// The bracketed spelling is computed once while parsing, so this accessor
    /// neither allocates nor mutates the Uri and may be called concurrently.
    [[nodiscard]] std::string_view get_host_literal() const noexcept;

    /// Return the port number.
    /// @return The port if explicitly set in the URI, or 0 if absent
    ///         (including when no well-known default exists for the scheme).
    [[nodiscard]] int get_port() const noexcept;

    /// Return the path component.
    /// e.g. for "https://example.com/api/v1" -> "/api/v1"
    /// @return The URI path, or empty string if not present.
    ///         For scheme URIs with an empty path, returns "/".
    [[nodiscard]] std::string_view get_path() const noexcept;

    /// Return the query string (without the leading '?').
    /// e.g. for "https://example.com/path?key=val" -> "key=val"
    /// @return The query string, or empty string if not present.
    [[nodiscard]] std::string_view get_query_string() const noexcept;

    /// Parse the query string and return decoded key-value pairs.
    /// Empty query string yields an empty vector.
    /// Empty segments (e.g. from "&&") are silently skipped.
    /// Malformed percent-encoding (e.g. "%GG", trailing "%") is preserved as-is.
    ///
    /// @param plus_to_space  When true, '+' is decoded as space
    ///                       (application/x-www-form-urlencoded convention).
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> get_query_params(bool plus_to_space = true) const;

    /// Return the request target in origin-form ("/path?query"), defaulting an
    /// empty path to "/". Preserves an explicit empty query delimiter ("?").
    [[nodiscard]] std::string target() const;

    /// Return the origin (schema://host_literal), omitting the port when absent
    /// or when it matches the well-known default for the scheme (e.g. 443 for https).
    /// @return The origin string (e.g. "https://example.com").
    [[nodiscard]] std::string get_origin() const;

    /// Return the original raw URI string as passed to parse().
    /// @return The raw URI string passed to Uri::parse().
    [[nodiscard]] std::string_view get_raw_uri() const noexcept;

private:
    Uri() = default;

    /// Offset-based slice into raw_uri_.
    struct Slice {
        std::size_t pos = 0;
        std::size_t len = 0;

        [[nodiscard]] std::string_view view(const std::string& s) const noexcept {
            return std::string_view(s).substr(pos, len);
        }

        [[nodiscard]] bool empty() const noexcept { return len == 0; }

        void assign(std::size_t p, std::size_t l) noexcept {
            pos = p;
            len = l;
        }
    };

    [[nodiscard]] std::string_view view(const Slice& s) const noexcept { return s.view(raw_uri_); }

    /// Return the well-known default port for a given scheme, or 0 if unknown.
    static int default_port_for(std::string_view scheme) noexcept;

    /// Parsing body of parse(); parse() wraps it to enforce postconditions.
    static std::expected<Uri, UriError> parse_impl(std::string_view uri);

    /// Parse a host:port authority string into host slice and optional explicit port.
    static std::expected<void, UriError> parse_authority(std::string_view auth, Slice& host_out,
                                                         std::optional<std::uint16_t>& port_out, bool& is_ipv6_out,
                                                         std::size_t auth_raw_offset);

    std::string raw_uri_;  ///< sole string buffer owner
    Slice schema_;
    Slice host_;
    bool is_ipv6_ = false;
    std::optional<std::uint16_t> port_;  ///< engaged only when an explicit port was present in the URI
    Slice path_;
    Slice query_string_;
    std::string host_bracketed_;  ///< "[host]" spelling of an IPv6 host; empty otherwise
};

/// Reassemble an origin and target into an absolute URI, bracketing IPv6 hosts.
[[nodiscard]] std::string make_absolute_url(std::string_view scheme, std::string_view host, std::uint16_t port,
                                            std::string_view target);

}  // namespace support

#endif  // YADDNSC_SUPPORT_URI_URI_H
