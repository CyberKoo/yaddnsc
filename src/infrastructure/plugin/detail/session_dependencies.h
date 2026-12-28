#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_SESSION_DEPENDENCIES_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_SESSION_DEPENDENCIES_H

#include <chrono>
#include <memory>

#include "infrastructure/http/types.h"

namespace http {
class ConnectionPool;
}  // namespace http

namespace logging {
class ExternalLogger;
}  // namespace logging

namespace plugin {
class Bridge;

/// Non-owning host capabilities borrowed from the enclosing `coro::run` scope.
/// Guaranteed to outlive every `cycle_nursery` drain; never owned by a session.
struct BorrowedHost {
    const logging::ExternalLogger& logger;
    http::ConnectionPool* http_pool{nullptr};
};

/// Shared per-gateway capabilities passed to every DriverSession.
/// `http` and `bridge` are shared-owned so an abandoned session still draining
/// on `cycle_nursery` stays valid even if `DriverGateway` is destroyed early;
/// `host` is borrowed from the enclosing loop/logging scope.
struct SessionDependencies {
    BorrowedHost host;
    std::shared_ptr<const http::Options> http;
    std::chrono::milliseconds exchange_budget;
    /// Stateless worker-to-loop HTTP bridge shared across all sync update
    /// sessions created by the same DriverGateway.
    std::shared_ptr<Bridge> bridge;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_SESSION_DEPENDENCIES_H
