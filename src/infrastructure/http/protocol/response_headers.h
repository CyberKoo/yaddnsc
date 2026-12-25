//
// http — pure synchronous HTTP/1.x response header & trailer parsing.
//
// Isolates picohttpparser and RFC 7230/9112 smuggling validation from async
// stream I/O so header/trailer parsers stay independently testable.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_RESPONSE_HEADERS_H
#define YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_RESPONSE_HEADERS_H

#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/types.h"

namespace http::protocol {

enum class HeaderParseStatus { OK, INCOMPLETE, ERROR };

enum class BodyFraming {
    ABSENT,
    ZERO_LENGTH,
    FIXED,
    CHUNKED,
    UNTIL_EOF,
};

/// Result of one incremental response-header parse attempt.
struct HeaderOutcome {
    HeaderParseStatus parse_status = HeaderParseStatus::ERROR;
    int status = 0;
    int minor_version = 1;
    std::size_t header_end = 0;
    std::size_t content_length = 0;
    bool has_content_length = false;
    bool is_chunked = false;
    bool has_transfer_encoding = false;
    bool connection_close = false;
    bool connection_keep_alive = false;
    std::optional<unsigned> keep_alive_max;
    std::optional<unsigned> keep_alive_timeout;
    std::multimap<std::string, std::string> headers;
    Error error{ErrorCode::RESPONSE_PARSE_FAILED, {}};
};

/// True if `value` contains a bare LF (not preceded by CR).
[[nodiscard]] bool has_bare_lf(std::string_view value) noexcept;

/// Parse the accumulated bytes as HTTP/1.x response headers in one pass.
[[nodiscard]] HeaderOutcome parse_headers(std::string_view buffer, const Limits& limits);

/// Parse a complete chunked trailer block ending with CRLF (empty) or CRLFCRLF.
[[nodiscard]] std::expected<std::multimap<std::string, std::string>, Error> parse_trailers(std::string_view bytes);

/// Determine body framing for a final (non-1xx, non-101) response.
[[nodiscard]] BodyFraming body_framing(const HeaderOutcome& headers, Method method) noexcept;

}  // namespace http::protocol

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_RESPONSE_HEADERS_H
