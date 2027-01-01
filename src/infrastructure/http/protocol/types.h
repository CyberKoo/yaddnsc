//
// http/protocol — pure HTTP wire vocabulary shared by HTTP/1.x and HTTP/2
// (zero network or coroutine deps).
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_TYPES_H
#define YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_TYPES_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace http {

/// HTTP versions this client emits.
enum class HttpVersion {
    AUTO,
    V1_0,
    V1_1,
    V2,
};

/// Human-readable HTTP version label for diagnostics ("HTTP/1.0", "HTTP/1.1", "HTTP/2").
[[nodiscard]] constexpr std::string_view http_version_label(const HttpVersion version) noexcept {
    switch (version) {
        case HttpVersion::V1_0:
            return "HTTP/1.0";
        case HttpVersion::V1_1:
            return "HTTP/1.1";
        case HttpVersion::V2:
            return "HTTP/2";
        case HttpVersion::AUTO:
            return "HTTP";
    }
    std::unreachable();
}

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

namespace protocol {

/// A decoded HTTP response shared by HTTP/1.x and HTTP/2: status, framing
/// facts, headers (original casing), trailers and body.
///
/// Ownership: owns the body; text()/bytes() are views into it, valid for the
/// lifetime of this value.
struct RawResponse {
    int status{0};
    /// What the peer said about the connection this response arrived on. The
    /// reuse decision belongs to the caller that owns that connection.
    ResponseFraming framing{};
    std::multimap<std::string, std::string> headers;
    std::multimap<std::string, std::string> trailers;
    std::string body;

    /// The body as text (no encoding conversion).
    [[nodiscard]] std::string_view text() const noexcept { return body; }

    /// The body as raw octets.
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept {
        return {reinterpret_cast<const std::uint8_t*>(body.data()), body.size()};
    }

    /// Body size in octets.
    [[nodiscard]] std::size_t size() const noexcept { return body.size(); }
};

}  // namespace protocol

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_TYPES_H
