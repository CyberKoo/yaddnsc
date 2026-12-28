//
// http — unified coroutine HTTP exchange entry points.
//
// `Options` holds pure request policy, `ConnectionPool` owns reusable
// connections and LRU/TTL state, and `http::exchange` coordinates validation,
// redirects, and hop dispatch (unpooled or pooled).
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_EXCHANGE_H
#define YADDNSC_INFRASTRUCTURE_HTTP_EXCHANGE_H

#include <expected>
#include <string>

#include "coro/task.hpp"
#include "infrastructure/http/error.h"
#include "infrastructure/http/types.h"

namespace http {

class ConnectionPool;

/// Perform an HTTP exchange against an absolute `http://` or `https://` URL.
///
/// When `pool` is non-null, hops reuse and populate `pool` across same-origin
/// and cross-origin redirects; multiple callers with distinct `Options` may
/// share one loop-local pool, with isolation enforced by the pool key.
/// When `pool` is null, each hop opens and closes its own connection directly
/// with zero pool allocation.
///
/// Lifetime: borrows `options` (and `pool`, if non-null) until the returned
/// task completes; a non-null `pool` must outlive every exchange started
/// against it.
/// Failure: expected<Response, Error>. A lost connection is retried once for an
/// idempotent HTTP method (RFC 9110 §9.2.2), or an explicitly replay-safe
/// request on a reused connection.
/// Cancellation: surfaces as `coro::Cancelled`; deadlines belong to the
/// caller's cancel scope.
/// Thread safety: loop thread only when `pool` is non-null.
[[nodiscard]] coro::Task<std::expected<Response, Error>> exchange(std::string url, const Request& request,
                                                                  const Options& options,
                                                                  ConnectionPool* pool = nullptr);

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_EXCHANGE_H
