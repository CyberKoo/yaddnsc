//
// http — full HTTP/1.x request-response exchange over a net::Stream.
//
// The protocol layer is transport-agnostic: it drives any net::Stream, so a
// test can script an in-memory stream. Cancellation is the awaiting task's
// cancel scope and surfaces as `coro::Cancelled`. There is no timeout
// parameter.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_EXCHANGE_H
#define YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_EXCHANGE_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "coro/task.hpp"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/types.h"

namespace net {
class Stream;
}  // namespace net

namespace http::protocol {

struct WireRequest;

/// A decoded response: status, headers (original casing), trailers and body.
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

/// Perform one request-response exchange on an already-connected stream.
///
/// Does not connect: the caller owns stream lifecycle. `pending` carries bytes
/// read past the previous response so a keep-alive stream can serve several
/// exchanges; it is updated in place.
///
/// The wire request must already have passed the request builder's validation
/// (see `http::validate_wire_request`); this layer serializes what it is handed
/// and parses the response.
///
/// Lifetime: the coroutine frame borrows `stream`, `request` and `pending`, so
/// all three must outlive the returned task (they do when the task is awaited
/// inline, which is the only supported use).
/// Failure: expected<RawResponse, Error>; a transport cancellation is
/// `coro::Cancelled`; a peer close mid-message or socket error is
/// CONNECTION_LOST. A close-delimited body succeeds only at IoError::END_OF_STREAM.
[[nodiscard]] coro::Task<std::expected<RawResponse, Error>> exchange(net::Stream& stream, const WireRequest& request,
                                                                     const Limits& limits, std::string& pending);

/// One-shot overload for callers that own the whole connection.
[[nodiscard]] coro::Task<std::expected<RawResponse, Error>> exchange(net::Stream& stream, const WireRequest& request,
                                                                     const Limits& limits);

}  // namespace http::protocol

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_PROTOCOL_EXCHANGE_H
