//
// http/detail — single-hop unpooled exchange implementation.
//

#include "hop_exchange.h"

#include <expected>
#include <utility>

#include <spdlog/spdlog.h>

#include "infrastructure/http/detail/pooled_connection.h"
#include "infrastructure/http/detail/protocol_negotiation.h"
#include "infrastructure/http/detail/retry_policy.h"
#include "infrastructure/http/detail/transport.h"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/transport/stream.h"
#include "support/redact.hpp"

namespace http::detail {

coro::Task<std::expected<protocol::RawResponse, Error>> exchange_unpooled_hop(const Origin& origin,
                                                                              const protocol::WireRequest& wire,
                                                                              const bool replay_safe,
                                                                              const Options& options) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto addresses = co_await resolve_host(origin.host, options);
        if (!addresses) {
            co_return std::unexpected(std::move(addresses.error()));
        }
        auto stream = co_await connect_stream(origin.scheme, origin.host, *addresses, origin.port, options);
        if (!stream) {
            co_return std::unexpected(std::move(stream.error()));
        }

        auto conn = make_negotiated_connection(std::move(*stream), origin, options);
        if (!conn.has_value()) {
            co_return std::unexpected(std::move(conn.error()));
        }
        std::expected<protocol::RawResponse, ExchangeFailure> result;
        {
            auto lease = (*conn)->acquire_lease();
            result = co_await lease.connection().exchange(wire, options, /*force_close=*/true, /*reused=*/false);
        }
        (*conn)->close();
        if (result) {
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG(R"({} {} "{}://{}{}" -> {}, {} bytes)", http_version_label(result->framing.version),
                             protocol::method_name(wire.method), origin.scheme,
                             make_host_header(origin.scheme, origin.host, origin.port),
                             support::redacted_url(wire.target), result->status, result->body.size());
            }
            co_return std::move(*result);
        }

        if (!should_retry_exchange(result.error(), wire.method, replay_safe, /*reused=*/false, attempt)) {
            co_return std::unexpected(std::move(result.error().error));
        }
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("HTTP retrying {} \"{}\" on a fresh connection: {}", protocol::method_name(wire.method),
                         support::redacted_url(wire.target), result.error().error.message);
        }
    }

    co_return std::unexpected(Error{ErrorCode::CONNECTION_LOST, "HTTP exchange failed after replay"});
}

}  // namespace http::detail
