#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_REDIRECT_EXCHANGE_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_REDIRECT_EXCHANGE_H

#include <expected>
#include <string>

#include "coro/task.hpp"
#include "infrastructure/http/error.h"
#include "infrastructure/http/types.h"

namespace http {
class ConnectionPool;

namespace detail {

/// Execute one logical HTTP exchange (including redirect hops).
///
/// When `pool` is non-null, every hop goes through `pool` so same-origin and
/// cross-origin redirects reuse and populate pooled connections seamlessly.
/// When `pool` is null, every hop opens and closes its own connection directly
/// without constructing any pool state.
/// Lifetime: borrows `options` and `pool` through completion.
/// Thread safety: loop thread only.
[[nodiscard]] coro::Task<std::expected<Response, Error>> exchange_redirects(std::string url, const Request& request,
                                                                            const Options& options,
                                                                            ConnectionPool* pool = nullptr);

}  // namespace detail
}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_REDIRECT_EXCHANGE_H
