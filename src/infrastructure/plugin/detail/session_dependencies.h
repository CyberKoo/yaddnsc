#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_SESSION_DEPENDENCIES_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_SESSION_DEPENDENCIES_H

#include <chrono>

#include "coro/host.h"
#include "infrastructure/http/types.h"

namespace logging {
class ExternalLogger;
}  // namespace logging

namespace plugin {

/// Concrete loop-side capabilities used to create one driver session. The
/// logger and loop poster are borrowed and must outlive the session.
struct SessionDependencies {
    const logging::ExternalLogger& logger;
    coro::LoopPoster poster;
    coro::NurseryToken cycle_nursery;
    http::Options http;
    std::chrono::milliseconds exchange_budget;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_SESSION_DEPENDENCIES_H
