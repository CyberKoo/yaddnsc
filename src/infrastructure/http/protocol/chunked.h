//
// http — RFC 9112 §7.1 chunked transfer-coding grammar and stream reader.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_CHUNKED_H
#define YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_CHUNKED_H

#include <cstddef>
#include <expected>
#include <map>
#include <string>
#include <string_view>

#include "coro/task.hpp"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/types.h"

namespace net {
class Stream;
}  // namespace net

namespace http::protocol {

class ReadWindow;

struct ChunkedBody {
    std::string body;
    std::multimap<std::string, std::string> trailers;
};

/// Validate chunk-ext syntax per RFC 9112 §7.1.1.
[[nodiscard]] bool valid_chunk_extensions(std::string_view extensions) noexcept;

/// Parse a chunk-size line (hex digits plus optional chunk-ext).
[[nodiscard]] std::expected<std::size_t, Error> parse_chunk_size(std::string_view line);

/// Read a chunked body (and its trailers) from `stream` through `window`.
[[nodiscard]] coro::Task<std::expected<ChunkedBody, Error>> read_chunked_body(net::Stream& stream, ReadWindow& window,
                                                                              const Limits& limits,
                                                                              std::string_view context);

}  // namespace http::protocol

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_CHUNKED_H
