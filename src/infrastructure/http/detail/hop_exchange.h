//
// http/detail — single-hop pooled and unpooled exchange seams.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_HOP_EXCHANGE_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_HOP_EXCHANGE_H

#include <expected>

#include "coro/task.hpp"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/types.h"
#include "infrastructure/http/types.h"

namespace http {
class ConnectionPool;

namespace protocol {
struct WireRequest;
}  // namespace protocol

namespace detail {

/// Run one validated request/response hop through `pool` (implemented in
/// `connection_pool.cpp`). `force_close` is computed once by the caller so the
/// wire `Connection: close` header and pool retention cannot drift.
[[nodiscard]] coro::Task<std::expected<protocol::RawResponse, Error>> exchange_pooled_hop(
    ConnectionPool& pool, const Origin& origin, const protocol::WireRequest& wire, bool replay_safe, bool force_close,
    const Options& options);

/// Run one validated request/response hop without a ConnectionPool: allocates
/// no pool containers, forces connection close, and retries once on eligible
/// failures.
[[nodiscard]] coro::Task<std::expected<protocol::RawResponse, Error>> exchange_unpooled_hop(
    const Origin& origin, const protocol::WireRequest& wire, bool replay_safe, const Options& options);

}  // namespace detail
}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_HOP_EXCHANGE_H
