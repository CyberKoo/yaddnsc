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

#include <expected>
#include <string>

#include "coro/task.hpp"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/types.h"

namespace net {
class Stream;
}  // namespace net

namespace http::protocol {

struct WireRequest;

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
