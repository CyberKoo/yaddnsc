#include "redirect_exchange.h"

#include <coroutine>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

#include <spdlog/spdlog.h>
#include <yaddnsc/util/format.hpp>

#include "infrastructure/http/detail/redirect.h"
#include "infrastructure/http/detail/session.h"
#include "infrastructure/http/detail/session_policy.h"
#include "infrastructure/http/detail/transport.h"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/exchange.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/transport/stream.h"
#include "support/fmt.hpp"
#include "support/uri/uri.h"

namespace http::detail {

struct SessionLockedAccess {
    static coro::Task<std::expected<Response, Error>> exchange(Session& session, std::string target,
                                                               const Request& request) {
        return session.exchange_locked(std::move(target), request);
    }
};

namespace {

/// Stateless single-hop exchange for transient clients and cross-origin
/// redirects: always signals Connection: close because the stream is closed
/// unconditionally when this hop completes.
coro::Task<std::expected<Response, Error>> exchange_once(const Origin& origin, std::string target,
                                                         const Request& request, const Options& options) {
    auto wire =
        build_validated_wire_request(request, origin.scheme, origin.host, origin.port, std::move(target), options,
                                     /*force_close=*/true);
    if (!wire) {
        co_return std::unexpected(std::move(wire.error()));
    }
    auto addresses = co_await resolve_host(origin.host, options);
    if (!addresses) {
        co_return std::unexpected(std::move(addresses.error()));
    }
    const auto attempt = [&]() -> coro::Task<std::expected<protocol::RawResponse, Error>> {
        auto stream = co_await connect_stream(origin.scheme, origin.host, *addresses, origin.port, options);
        if (!stream) {
            co_return std::unexpected(std::move(stream.error()));
        }
        struct StreamCloseGuard {
            net::Stream* stream;
            ~StreamCloseGuard() noexcept { stream->close(); }
        } close_guard{stream->get()};
        co_return co_await protocol::exchange(**stream, *wire, options.limits);
    };
    auto raw = co_await attempt();
    if (!raw && raw.error().code == ErrorCode::CONNECTION_LOST &&
        SessionPolicy::may_replay(wire->method, request.replay_safe, /*reused=*/false)) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("HTTP connection lost for {} \"{}\"; replaying on fresh connection",
                         protocol::method_name(wire->method), redacted_url(wire->target));
        }
        addresses = co_await resolve_host(origin.host, options);
        if (!addresses) {
            co_return std::unexpected(std::move(addresses.error()));
        }
        raw = co_await attempt();
    }
    if (!raw) {
        co_return std::unexpected(std::move(raw.error()));
    }
    co_return Response{raw->status, std::move(raw->body), std::move(raw->headers), std::move(raw->trailers)};
}

coro::Task<std::expected<Response, Error>> exchange_hop(const Origin& origin, std::string target,
                                                        const Request& request, const Options& options,
                                                        Session* session, const bool session_locked) {
    if (session != nullptr) {
        if (session_locked) {
            co_return co_await SessionLockedAccess::exchange(*session, std::move(target), request);
        }
        co_return co_await session->exchange(std::move(target), request);
    }
    co_return co_await exchange_once(origin, std::move(target), request, options);
}

}  // namespace

coro::Task<std::expected<Response, Error>> exchange_redirects(support::Uri current_uri, const Request& initial_request,
                                                              const Options& options, Session* initial_session,
                                                              bool session_locked) {
    Origin origin{
        .scheme = std::string(current_uri.get_schema()),
        .host = std::string(current_uri.get_host()),
        .port = effective_port(current_uri),
    };
    std::string target = current_uri.target();
    std::optional<Request> redirected_request;

    for (int redirect_count = 0;; ++redirect_count) {
        if ((origin.scheme != "http" && origin.scheme != "https") || origin.host.empty()) {
            co_return std::unexpected(
                Error{ErrorCode::INVALID_URL,
                      initial_session != nullptr
                          ? "invalid request URL"
                          : fmt::format(R"(invalid URL: "{}")", redacted_url(current_uri.get_raw_uri()))});
        }
        const Request& active_request = redirected_request ? *redirected_request : initial_request;
        auto response =
            co_await exchange_hop(origin, std::move(target), active_request, options, initial_session, session_locked);
        if (!response) {
            co_return std::unexpected(std::move(response.error()));
        }
        auto eval = evaluate_redirect(response->status(), response->headers(), redirect_count, options, active_request,
                                      current_uri);
        if (!eval.plan) {
            if (eval.limit_reached) {
                co_return std::unexpected(Error{ErrorCode::REDIRECT_LIMIT_EXCEEDED, "redirect limit exceeded"});
            }
            co_return std::move(*response);
        }
        if (eval.plan->cross_origin) {
            initial_session = nullptr;
            session_locked = false;
        }
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("HTTP redirect {} \"{}\" -> \"{}\"", response->status(),
                         redacted_url(current_uri.get_raw_uri()), redacted_url(eval.plan->uri.get_raw_uri()));
        }
        redirected_request = std::move(eval.plan->next);
        current_uri = std::move(eval.plan->uri);
        origin = std::move(eval.plan->origin);
        target = std::move(eval.plan->target);
    }
}

coro::Task<std::expected<Response, Error>> exchange_redirects(std::string url, const Request& request,
                                                              const Options& options, Session* initial_session,
                                                              const bool session_locked) {
    auto uri = support::Uri::parse(url);
    if (!uri || (uri->get_schema() != "http" && uri->get_schema() != "https") || uri->get_host().empty()) {
        co_return std::unexpected(
            Error{ErrorCode::INVALID_URL, initial_session != nullptr
                                              ? "invalid request URL"
                                              : fmt::format(R"(invalid URL: "{}")", redacted_url(url))});
    }
    co_return co_await exchange_redirects(std::move(*uri), request, options, initial_session, session_locked);
}

}  // namespace http::detail
