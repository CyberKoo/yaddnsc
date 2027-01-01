//
// http/h2 — pure RFC 9113 HTTP/2 header validation and normalization.
//
// Zero nghttp2, coroutine, or network dependencies: converts a resolved
// WireRequest into ordered HTTP/2 header fields and validates peer-sent
// response/trailer headers and Content-Length values.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_H2_HEADERS_H
#define YADDNSC_INFRASTRUCTURE_HTTP_H2_HEADERS_H

#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/wire.h"

namespace http::protocol {

/// Single HTTP/2 header field ready for HPACK encoding.
struct H2HeaderField {
    std::string name;
    std::string value;
    bool no_index{false};  ///< True for sensitive credentials (HPACK never-indexed).
};

/// Ordered pseudo-headers followed by normalized regular headers.
struct H2RequestHeaders {
    std::vector<H2HeaderField> fields;
};

/// RFC 7541 §4.1 header list entry size (`name + value + 32`), saturating on overflow.
[[nodiscard]] std::size_t hpack_entry_size(std::string_view name, std::string_view value) noexcept;

/// True for credential-bearing lowercase header names that must never be indexed.
[[nodiscard]] bool is_sensitive_header_name(std::string_view lower_name) noexcept;

/// True for HTTP/1.x hop-by-hop headers forbidden in HTTP/2 (RFC 9113 §8.2.2).
[[nodiscard]] bool is_forbidden_h2_header_name(std::string_view lower_name) noexcept;

/// Build ordered HTTP/2 request headers from a resolved WireRequest.
/// Emits `:method`, `:scheme`, `:authority`, `:path` in order, lowercases all
/// regular header names, strips `host` and HTTP/1.x connection-specific fields,
/// permits only `te: trailers`, and marks sensitive fields `no_index = true`.
[[nodiscard]] std::expected<H2RequestHeaders, Error> build_h2_request_headers(const WireRequest& request,
                                                                              std::string_view scheme,
                                                                              std::string_view authority);

/// Strictly parse an HTTP/2 `:status` pseudo-header (exact 3 ASCII digits in 100..599).
[[nodiscard]] std::expected<int, Error> parse_h2_status(std::string_view value);

/// Validate one peer-sent HTTP/2 response header or trailer field (RFC 9113 §8.2).
[[nodiscard]] std::expected<void, Error> validate_h2_response_header(std::string_view name, std::string_view value,
                                                                     bool in_trailers);

/// Validate and collapse HTTP/2 `content-length` header entries.
/// Duplicate identical values collapse to one; conflicting or malformed values fail.
[[nodiscard]] std::expected<std::optional<std::size_t>, Error> parse_h2_content_length(
    const std::multimap<std::string, std::string>& headers);

}  // namespace http::protocol

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_H2_HEADERS_H
