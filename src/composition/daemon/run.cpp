#include "run.h"

#include <cstdlib>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <spdlog/spdlog.h>

#include "application/environment_validator.h"
#include "application/ports/stop_signal.h"
#include "application/requests.h"
#include "application/services.h"
#include "application/tasks/main_loop.h"
#include "composition/shared/config_loading.h"
#include "composition/shared/driver_assembly.h"
#include "composition/shared/gateway_host.hpp"
#include "composition/shared/network_assembly.h"
#include "composition/shared/policy.h"
#include "composition/shared/process_logging.h"
#include "composition/shared/traced_loop.h"
#include "coro/loop.h"
#include "coro/stop_signals.h"
#include "coro/task.hpp"
#include "domain/config/runtime_config.h"
#include "infrastructure/dns/resolver/dispatcher.h"
#include "infrastructure/http/types.h"
#include "infrastructure/ip_source/adapter.h"
#include "infrastructure/ip_source/system_network_interfaces.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "infrastructure/plugin/driver_gateway.h"

namespace composition::daemon::detail {

int run_exit_code(const app::MainLoopOutcome outcome) noexcept {
    return outcome == app::MainLoopOutcome::GRACEFUL_SHUTDOWN ? EXIT_SUCCESS : EXIT_FAILURE;
}

}  // namespace composition::daemon::detail

namespace {

class CoroStopSignalAdapter final : public app::StopSignalPort {
public:
    explicit CoroStopSignalAdapter(const coro::StopSignals& signals) noexcept : signals_(signals) {}

    [[nodiscard]] bool stop_requested() const noexcept override { return signals_.requested(); }

    [[nodiscard]] coro::Task<void> wait_for_stop() override { return signals_.wait(); }

private:
    const coro::StopSignals& signals_;
};

/// Cooperative control-flow signal for SIGINT/SIGTERM observed during
/// synchronous startup, deliberately not a std::exception.
struct StartupInterrupted {};

/// Tier 1 immutable startup assets. Must outlive the event loop so loaded
/// driver shared libraries remain mapped until every offload worker has joined
/// and every session has retired.
struct StartupAssets {
    domain::RuntimeConfig config;
    plugin::DriverCatalog catalog;
    http::Options http_options;
    std::unique_ptr<dns::Dispatcher> dispatcher;
};

void checkpoint(const coro::StopSignals& signals) {
    if (signals.requested()) {
        throw StartupInterrupted{};
    }
}

[[nodiscard]] std::string format_catalog_error(const composition::detail::CatalogLoadError& error) {
    if (error.kind == composition::detail::CatalogLoadError::Kind::PLUGIN) {
        return "Failed to load driver plugin: " + error.message;
    }
    return error.message;
}

[[nodiscard]] std::expected<StartupAssets, std::string> assemble_assets(const app::DaemonRequest& request,
                                                                        const coro::StopSignals& signals) {
    checkpoint(signals);
    auto config = composition::detail::load_runtime_config(request.config_path);
    if (!config.has_value()) {
        return std::unexpected(composition::detail::format_config_errors(config.error()));
    }

    checkpoint(signals);
    auto catalog = composition::detail::load_catalog(config->drivers);
    if (!catalog.has_value()) {
        return std::unexpected(format_catalog_error(catalog.error()));
    }

    checkpoint(signals);
    const ipsource::SystemNetworkInterfaces interfaces;
    if (const auto env = app::validate_environment(*config, *catalog, interfaces); !env.has_value()) {
        return std::unexpected(composition::detail::format_config_errors(env.error()));
    }

    checkpoint(signals);
    auto tls_context = composition::detail::make_default_tls_context();

    checkpoint(signals);
    auto network = composition::detail::make_shared_network_resources(config->resolver, std::move(tls_context));
    auto http_options = composition::detail::make_coro_http_options(network);
    auto dispatcher = composition::detail::make_dispatcher(config->resolver, network);
    if (!dispatcher.has_value()) {
        return std::unexpected(std::move(dispatcher.error().message));
    }

    checkpoint(signals);
    return StartupAssets{
        .config = std::move(*config),
        .catalog = std::move(*catalog),
        .http_options = std::move(http_options),
        .dispatcher = std::move(*dispatcher),
    };
}

/// Perform blocking startup assembly on the main thread, then run the daemon
/// coroutine loop. Owns the post-bootstrap exception boundary so any unhandled
/// defect is logged while ProcessLogging is still active to drain it.
[[nodiscard]] int run_daemon(const app::DaemonRequest& request, const coro::StopSignals& signals,
                             const composition::detail::ProcessLogging& logging) {
    try {
        // --- Tier 1: immutable startup assets (must outlive the event loop) ---
        const auto assets = assemble_assets(request, signals);
        if (!assets.has_value()) {
            SPDLOG_ERROR("{}", assets.error());
            return EXIT_FAILURE;
        }

        // --- Tier 2: port adapters and event loop (loop tears down first) -----
        // `loop` is declared last so it joins offload workers before any port
        // adapter, resolver, or driver shared library is destroyed.
        ipsource::IpSourceAdapter ip_source{assets->http_options};
        CoroStopSignalAdapter stop_signal{signals};
        composition::detail::TracedLoop loop{logging};

        const auto outcome = composition::detail::run_with_driver_gateway(
            loop.get(), assets->catalog, logging.logger(), assets->http_options,
            [&](plugin::DriverGateway& gateway) -> coro::Task<app::MainLoopOutcome> {
                const app::Services services{
                    .resolver = *assets->dispatcher,
                    .ip_source = ip_source,
                    .gateway = gateway,
                    .logger = logging.logger(),
                    .policy = composition::detail::UPDATE_POLICY,
                };
                return app::main_loop(assets->config, services, gateway, stop_signal);
            });
        return composition::daemon::detail::run_exit_code(outcome);
    } catch (const StartupInterrupted&) {
        SPDLOG_INFO("Received stop signal during startup, shutting down...");
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        SPDLOG_CRITICAL("Unhandled exception: {}", e.what());
        return EXIT_FAILURE;
    }
}

}  // namespace

int composition::daemon::run(const app::DaemonRequest& request, const std::optional<app::LogLevel> log_level) {
    try {
        // StopSignals must outlive ProcessLogging so SIGINT/SIGTERM handling
        // covers startup and log drain, and previous dispositions are restored
        // only after the async drain thread has been joined.
        const coro::StopSignals signals;
        const composition::detail::ProcessLogging logging{log_level.value_or(app::LogLevel::INFO)};
        return run_daemon(request, signals, logging);
    } catch (const std::exception& error) {
        composition::detail::report_bootstrap_failure(error);
        return EXIT_FAILURE;
    }
}
