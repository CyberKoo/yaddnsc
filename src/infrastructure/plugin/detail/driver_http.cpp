//
// plugin — shared deadline-bounded HTTP exchange and ABI error translation.
//

#include "driver_http.h"

#include <chrono>
#include <expected>
#include <string_view>
#include <utility>

#include <spdlog/spdlog.h>
#include <yaddnsc/sdk/driver_abi.h>

#include "coro/scope.hpp"
#include "infrastructure/http/error.h"
#include "infrastructure/http/exchange.h"
#include "infrastructure/http/types.h"
#include "infrastructure/logging/level_enabled.h"
#include "support/redact.hpp"

namespace plugin::detail {

coro::Task<std::expected<http::Response, DriverHttpError>> execute_driver_http(
    const http::Options& options, http::ConnectionPool* pool, const std::chrono::steady_clock::time_point deadline,
    const std::string_view url, const http::Request& request) {
    auto outcome = co_await coro::with_deadline(deadline, http::exchange(std::string(url), request, options, pool));

    if (outcome.timed_out) {
        co_return std::unexpected(
            DriverHttpError{YADDNSC_STATUS_NETWORK_ERROR, "the API server did not respond in time", 0});
    }
    if (outcome.cancelled) {
        co_return std::unexpected(DriverHttpError{YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0});
    }
    if (!*outcome) {
        const auto& error = (*outcome).error();
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG(R"(Driver HTTP request to "{}" failed: {})", support::redacted_url(url), error.message);
        }
        co_return std::unexpected(DriverHttpError{
            YADDNSC_STATUS_NETWORK_ERROR, http::failure_reason("API server", error), error.retry_after_seconds});
    }
    co_return std::move(**outcome);
}

}  // namespace plugin::detail
