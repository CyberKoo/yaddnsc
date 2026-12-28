//
// ip_source — coroutine HTTP source.
//

#ifndef YADDNSC_INFRASTRUCTURE_IP_SOURCE_DETAIL_HTTP_H
#define YADDNSC_INFRASTRUCTURE_IP_SOURCE_DETAIL_HTTP_H

#include <string>

#include "coro/task.hpp"
#include "infrastructure/http/types.h"
#include "infrastructure/ip_source/detail/result.h"

namespace domain {
enum class AddressFamily;
}  // namespace domain

namespace http {
class ConnectionPool;
}  // namespace http

namespace ipsource {

/// HttpIpSource — fetch the local public address from an HTTP service.
///
/// Built on the coroutine http::exchange API; the address-family and interface
/// overrides are applied on top of the composition root's shared HTTP policy,
/// while an optional borrowed ConnectionPool lets repeated polls share keep-alive
/// connections without coupling policy to pool ownership.
/// Cancellation: awaits are scope checkpoints and propagate coro::Cancelled.
/// Thread safety: loop thread only.
class HttpIpSource final {
public:
    /// @param url             HTTP IP-detection endpoint.
    /// @param address_family  Expected response family (UNSPECIFIED accepts any).
    /// @param bind_interface  Outbound interface (empty = any).
    /// @param base_options    Shared HTTP policy (user agent, resolver, CA).
    /// @param pool            Optional borrowed connection pool (must outlive resolve()).
    HttpIpSource(std::string url, domain::AddressFamily address_family, std::string bind_interface,
                 http::Options base_options, http::ConnectionPool* pool = nullptr);

    [[nodiscard]] coro::Task<Result> resolve();

private:
    std::string url_;
    domain::AddressFamily address_family_;
    http::Options options_;
    http::ConnectionPool* pool_{nullptr};
};

}  // namespace ipsource

#endif  // YADDNSC_INFRASTRUCTURE_IP_SOURCE_DETAIL_HTTP_H
