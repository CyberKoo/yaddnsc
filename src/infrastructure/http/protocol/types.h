//
// http/protocol — pure HTTP/1.x wire vocabulary (zero network or coroutine deps).
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_TYPES_H
#define YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_TYPES_H

#include <cstddef>
#include <optional>

namespace http {

/// HTTP versions this client emits.
enum class HttpVersion {
    V1_0,
    V1_1,
};

/// Request methods this client emits.
enum class Method {
    GET,
    POST,
    PUT,
    DELETE,
    PATCH,
    HEAD,
    OPTIONS,
};

/// What one exchange observed about the connection its response arrived on.
struct ResponseFraming {
    HttpVersion version{HttpVersion::V1_1};
    bool self_delimiting{false};
    bool connection_close{false};
    bool keep_alive{false};
    std::optional<unsigned> max;
    std::optional<unsigned> timeout;
};

/// Size limits for a single exchange.
struct Limits {
    std::size_t max_header_bytes{64 * 1024};
    std::size_t max_body_bytes{16 * 1024 * 1024};
    std::size_t max_interim_responses{16};
};

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_TYPES_H
