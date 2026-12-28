#include "redirect_exchange.h"

#include <optional>
#include <utility>

#include <spdlog/spdlog.h>

#include "infrastructure/http/connection_pool.h"
#include "infrastructure/http/detail/h1_connection.h"
#include "infrastructure/http/detail/pooled_connection.h"
#include "infrastructure/http/detail/redirect.h"
#include "infrastructure/http/detail/session_policy.h"
#include "infrastructure/http/detail/transport.h"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/exchange.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/transport/stream.h"
#include "support/fmt.hpp"
#include "support/uri/uri.h"

namespace http::detail {
namespace {

/// Single-hop exchange without a ConnectionPool: allocates no pool containers,
/// forces Connection: close, and reuses H1Connection directly so pooled and
/// unpooled paths share identical wire/framing behavior.
coro::Task<std::expected<protocol::RawResponse, Error>> exchange_unpooled_hop(const Origin& origin,
                                                                              const protocol::WireRequest& wire,
                                                                              const bool replay_safe,
                                                                              const Options& options) {
    struct LeaseEnd {
        H1Connection& conn;

        ~LeaseEnd() noexcept { conn.end_exchange(); }
    };

    for (int attempt = 0; attempt < 2; ++attempt) {
        auto addresses = co_await resolve_host(origin.host, options);
        if (!addresses) {
            co_return std::unexpected(std::move(addresses.error()));
        }
        auto stream = co_await connect_stream(origin.scheme, origin.host, *addresses, origin.port, options);
        if (!stream) {
            co_return std::unexpected(std::move(stream.error()));
        }

        H1Connection conn{std::move(*stream), options.tls_context};
        conn.begin_exchange();
        std::expected<protocol::RawResponse, ExchangeFailure> result;
        {
            const LeaseEnd end{conn};
            result = co_await conn.exchange(wire, options, /*force_close=*/true, /*reused=*/false);
        }
        conn.close();
        if (result) {
            co_return std::move(*result);
        }

        if (!should_retry_exchange(result.error(), wire.method, replay_safe, /*reused=*/false, attempt)) {
            co_return std::unexpected(std::move(result.error().error));
        }
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("HTTP retrying {} \"{}\" on a fresh connection: {}", protocol::method_name(wire.method),
                         redacted_url(wire.target), result.error().error.message);
        }
    }

    co_return std::unexpected(Error{ErrorCode::CONNECTION_LOST, "HTTP exchange failed after replay"});
}

}  // namespace

coro::Task<std::expected<Response, Error>> exchange_redirects(std::string url, const Request& initial_request,
                                                              const Options& options, ConnectionPool* pool) {
    auto uri = support::Uri::parse(url);
    if (!uri || (uri->get_schema() != "http" && uri->get_schema() != "https") || uri->get_host().empty()) {
        co_return std::unexpected(
            Error{ErrorCode::INVALID_URL, fmt::format(R"(invalid URL: "{}")", redacted_url(url))});
    }

    support::Uri current_uri = std::move(*uri);
    Origin origin{
        .scheme = std::string(current_uri.get_schema()),
        .host = std::string(current_uri.get_host()),
        .port = effective_port(current_uri),
    };
    std::string target = current_uri.target();
    std::optional<Request> redirected_request;
    const bool force_close = pool == nullptr || !options.keep_alive || pool->policy().max_idle_connections == 0;

    for (int redirect_count = 0;; ++redirect_count) {
        if ((origin.scheme != "http" && origin.scheme != "https") || origin.host.empty()) {
            co_return std::unexpected(Error{
                ErrorCode::INVALID_URL, fmt::format(R"(invalid URL: "{}")", redacted_url(current_uri.get_raw_uri()))});
        }
        const Request& active_request = redirected_request ? *redirected_request : initial_request;
        auto wire = build_validated_wire_request(active_request, origin.scheme, origin.host, origin.port,
                                                 std::move(target), options, force_close);
        if (!wire) {
            co_return std::unexpected(std::move(wire.error()));
        }

        auto raw = pool != nullptr ? co_await exchange_pooled_hop(*pool, origin, *wire, active_request.replay_safe,
                                                                  force_close, options)
                                   : co_await exchange_unpooled_hop(origin, *wire, active_request.replay_safe, options);
        if (!raw) {
            co_return std::unexpected(std::move(raw.error()));
        }
        auto eval = evaluate_redirect(raw->status, raw->headers, redirect_count, options, active_request, current_uri);
        if (!eval.plan) {
            if (eval.limit_reached) {
                co_return std::unexpected(Error{ErrorCode::REDIRECT_LIMIT_EXCEEDED, "redirect limit exceeded"});
            }
            co_return Response{raw->status, std::move(raw->body), std::move(raw->headers), std::move(raw->trailers)};
        }
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("HTTP redirect {} \"{}\" -> \"{}\"", raw->status, redacted_url(current_uri.get_raw_uri()),
                         redacted_url(eval.plan->uri.get_raw_uri()));
        }
        redirected_request = std::move(eval.plan->next);
        current_uri = std::move(eval.plan->uri);
        origin = std::move(eval.plan->origin);
        target = std::move(eval.plan->target);
    }
}

}  // namespace http::detail
