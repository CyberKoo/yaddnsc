//
// plugin — shared deadline-bounded HTTP exchange and ABI error translation.
//

#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_DRIVER_HTTP_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_DRIVER_HTTP_H

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <yaddnsc/sdk/driver_abi.h>

#include "coro/task.hpp"
#include "infrastructure/http/types.h"

namespace http {
class ConnectionPool;
}  // namespace http

namespace plugin::detail {

struct DriverHttpError {
    yaddnsc_status status;
    std::string message;
    std::uint32_t retry_after_seconds{0};
};

/// Execute one driver HTTP request on the loop with a deadline, translating
/// timeout, cancellation, and HTTP client errors into the plugin ABI status
/// vocabulary. An optional borrowed `pool` enables connection reuse across
/// driver exchanges.
[[nodiscard]] coro::Task<std::expected<http::Response, DriverHttpError>> execute_driver_http(
    const http::Options& options, http::ConnectionPool* pool, std::chrono::steady_clock::time_point deadline,
    std::string_view url, const http::Request& request);

}  // namespace plugin::detail

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_DRIVER_HTTP_H
