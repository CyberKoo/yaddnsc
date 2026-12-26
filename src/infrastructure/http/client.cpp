#include "client.h"

#include <coroutine>
#include <utility>

#include "infrastructure/http/detail/redirect_exchange.h"
#include "infrastructure/http/detail/wire_request.h"

namespace http {

coro::Task<std::expected<Response, Error>> exchange(std::string url, const Request& request, const Options& options) {
    // Validate once at the entry point; the redirect loop and hop pipeline
    // treat request validity as an invariant.
    if (auto valid = validate_request(request); !valid) {
        co_return std::unexpected(std::move(valid.error()));
    }
    co_return co_await detail::exchange_redirects(std::move(url), request, options);
}

Client::Client(Options options) : options_(std::move(options)) {}

coro::Task<std::expected<Response, Error>> Client::exchange(std::string url, const Request& request) {
    co_return co_await http::exchange(std::move(url), request, options_);
}

}  // namespace http
