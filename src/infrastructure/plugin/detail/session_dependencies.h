#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_SESSION_DEPENDENCIES_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_SESSION_DEPENDENCIES_H

#include <chrono>
#include <memory>

#include "coro/host.h"
#include "infrastructure/http/types.h"

namespace logging {
class ExternalLogger;
}  // namespace logging

namespace plugin {
class Bridge;

/// Immutable loop-side capabilities shared across all driver sessions created
/// by one DriverGateway. The logger and loop poster are borrowed and must
/// outlive every session.
struct SessionDependencies {
    const logging::ExternalLogger& logger;
    coro::LoopPoster poster;
    std::shared_ptr<const http::Options> http;
    std::chrono::milliseconds exchange_budget;
    /// Stateless worker-to-loop HTTP bridge shared across all sync update
    /// sessions created by the same DriverGateway.
    std::shared_ptr<Bridge> bridge;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_SESSION_DEPENDENCIES_H
