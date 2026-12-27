#ifndef YADDNSC_COMPOSITION_DAEMON_STARTUP_H
#define YADDNSC_COMPOSITION_DAEMON_STARTUP_H

#include <expected>
#include <memory>
#include <string>

#include "application/requests.h"
#include "composition/shared/runtime_assembly.h"
#include "domain/config/runtime_config.h"
#include "infrastructure/dns/resolver/dispatcher.h"
#include "infrastructure/http/types.h"
#include "infrastructure/plugin/driver_catalog.h"

namespace composition::daemon::detail {

/// Tier 1 immutable startup assets assembled on the main thread before any
/// event loop exists. Must outlive the event loop so loaded driver shared
/// libraries remain mapped until every offload worker has joined and every
/// session has retired.
struct StartupAssets {
    domain::RuntimeConfig config;
    plugin::DriverCatalog catalog;
    http::Options http_options;
    std::unique_ptr<dns::Dispatcher> dispatcher;
};

/// Perform blocking Tier 1 startup assembly on the main thread before
/// `coro::run`: load and validate configuration, load driver plugins, verify
/// host interfaces, build shared TLS/network resources, and create the DNS
/// dispatcher. Invokes `checkpoint` before each blocking stage so cooperative
/// stop signals can abort startup without coupling this module to the
/// coroutine runtime.
[[nodiscard]] std::expected<StartupAssets, std::string> assemble_startup_assets(
    const app::DaemonRequest& request, const composition::detail::AssemblyCheckpoint& checkpoint = {});

}  // namespace composition::daemon::detail

#endif  // YADDNSC_COMPOSITION_DAEMON_STARTUP_H
