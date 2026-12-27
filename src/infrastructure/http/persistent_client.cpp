#include "persistent_client.h"

#include <coroutine>
#include <cstdint>
#include <expected>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <yaddnsc/util/format.hpp>

#include "infrastructure/http/detail/redirect_exchange.h"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/error.h"
#include "support/fmt.hpp"
#include "support/uri/uri.h"

namespace http {
namespace {

[[nodiscard]] std::expected<Origin, Error> parse_origin_checked(const std::string_view base_url) {
    auto parsed = support::Uri::parse(base_url);
    const std::string_view scheme = parsed.has_value() ? parsed->get_schema() : std::string_view{};
    if (!parsed.has_value() || (scheme != "http" && scheme != "https") || parsed->get_host().empty()) {
        return std::unexpected(
            Error{ErrorCode::INVALID_URL, fmt::format(R"(invalid base URL: "{}")", redacted_url(base_url))});
    }
    return Origin{.scheme = std::string(parsed->get_schema()),
                  .host = std::string(parsed->get_host()),
                  .port = effective_port(*parsed)};
}

[[nodiscard]] Origin parse_origin_or_throw(const std::string_view base_url) {
    auto origin = parse_origin_checked(base_url);
    if (!origin) {
        throw std::invalid_argument(origin.error().message);
    }
    return std::move(*origin);
}

}  // namespace

std::expected<std::unique_ptr<PersistentClient>, Error> PersistentClient::create(const std::string_view base_url,
                                                                                 Options options) {
    auto origin = parse_origin_checked(base_url);
    if (!origin) {
        return std::unexpected(std::move(origin.error()));
    }
    return std::make_unique<PersistentClient>(CreateKey{}, std::move(*origin), std::move(options));
}

PersistentClient::PersistentClient(const std::string_view base_url, Options options)
    : PersistentClient(CreateKey{}, parse_origin_or_throw(base_url), std::move(options)) {}

PersistentClient::PersistentClient(CreateKey, Origin origin, Options options)
    : session_(std::move(options), std::move(origin.scheme), std::move(origin.host), origin.port) {}

PersistentClient::~PersistentClient() = default;

coro::Task<std::expected<Response, Error>> PersistentClient::Lease::exchange(std::string target,
                                                                             const Request& request) {
    co_return co_await client_->exchange_impl(std::move(target), request, /*session_locked=*/true);
}

coro::Task<std::expected<PersistentClient::Lease, Error>> PersistentClient::acquire() {
    auto guard = co_await session_.admit();
    if (!guard) {
        co_return std::unexpected(std::move(guard.error()));
    }
    co_return Lease{this, std::move(*guard)};
}

coro::Task<std::expected<Response, Error>> PersistentClient::exchange(std::string target, const Request& request) {
    co_return co_await exchange_impl(std::move(target), request, /*session_locked=*/false);
}

coro::Task<std::expected<Response, Error>> PersistentClient::exchange_impl(std::string target, const Request& request,
                                                                           const bool session_locked) {
    if (auto valid = validate_request(request); !valid) {
        co_return std::unexpected(std::move(valid.error()));
    }
    if (target.empty()) {
        target = "/";
    }
    auto parsed = support::Uri::parse(target);
    if (!parsed) {
        co_return std::unexpected(
            Error{ErrorCode::INVALID_URL, fmt::format(R"(invalid URL: "{}")", redacted_url(target))});
    }
    if (!parsed->get_schema().empty()) {
        // Reject cross-origin absolute URLs instead of silently stripping the
        // host and sending the request to this client's bound origin.
        if (parsed->get_schema() != session_.scheme() || parsed->get_host() != session_.host() ||
            effective_port(*parsed) != session_.port()) {
            co_return std::unexpected(
                Error{ErrorCode::INVALID_URL,
                      fmt::format(R"(URL origin does not match persistent client: "{}")", redacted_url(target))});
        }
        co_return co_await detail::exchange_redirects(std::move(*parsed), request, session_.options(), &session_,
                                                      session_locked);
    }

    auto resolved = support::Uri::parse(make_absolute_url(session_.scheme(), session_.host(), session_.port(), target));
    if (!resolved) {
        co_return std::unexpected(Error{ErrorCode::INVALID_URL, "invalid request URL"});
    }
    co_return co_await detail::exchange_redirects(std::move(*resolved), request, session_.options(), &session_,
                                                  session_locked);
}

void PersistentClient::close() noexcept {
    session_.close();
}

}  // namespace http
