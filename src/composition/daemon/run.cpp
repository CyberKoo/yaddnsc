#include "run.h"

#include <cstdlib>
#include <exception>
#include <optional>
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

[[nodiscard]] bool startup_interrupted(const coro::StopSignals& signals) {
    if (!signals.requested()) {
        return false;
    }
    SPDLOG_INFO("Received stop signal during startup, shutting down...");
    return true;
}

/// Perform blocking startup assembly on the main thread, then run the daemon
/// coroutine loop. Owns the post-bootstrap exception boundary so any unhandled
/// defect is logged while ProcessLogging is still active to drain it.
[[nodiscard]] int run_daemon(const app::DaemonRequest& request, const coro::StopSignals& signals,
                             const composition::detail::ProcessLogging& logging) {
    try {
        if (startup_interrupted(signals)) {
            return EXIT_SUCCESS;
        }

        // --- Tier 1: immutable startup assets (must outlive the event loop) ---
        auto loaded_config = composition::detail::load_runtime_config(request.config_path);
        if (!loaded_config.has_value()) {
            SPDLOG_ERROR("{}", composition::detail::format_config_errors(loaded_config.error()));
            return EXIT_FAILURE;
        }
        const auto runtime_config = std::move(*loaded_config);
        if (startup_interrupted(signals)) {
            return EXIT_SUCCESS;
        }

        auto loaded_catalog = composition::detail::load_catalog(runtime_config.drivers);
        if (!loaded_catalog.has_value()) {
            if (loaded_catalog.error().kind == composition::detail::CatalogLoadError::Kind::PLUGIN) {
                SPDLOG_ERROR("Failed to load driver plugin: {}", loaded_catalog.error().message);
            } else {
                SPDLOG_ERROR("{}", loaded_catalog.error().message);
            }
            return EXIT_FAILURE;
        }
        // Must outlive `loop` so loaded driver shared libraries remain mapped
        // until every offload worker has joined and every session has retired.
        const auto driver_catalog = std::move(*loaded_catalog);
        if (startup_interrupted(signals)) {
            return EXIT_SUCCESS;
        }

        const ipsource::SystemNetworkInterfaces interfaces;
        if (const auto env = app::validate_environment(runtime_config, driver_catalog, interfaces); !env.has_value()) {
            SPDLOG_ERROR("{}", composition::detail::format_config_errors(env.error()));
            return EXIT_FAILURE;
        }
        if (startup_interrupted(signals)) {
            return EXIT_SUCCESS;
        }

        auto tls_context = composition::detail::make_default_tls_context();
        if (startup_interrupted(signals)) {
            return EXIT_SUCCESS;
        }

        const auto http_options =
            composition::detail::make_coro_http_options(runtime_config.resolver, std::move(tls_context));
        auto created_dispatcher = composition::detail::make_dispatcher(runtime_config.resolver, http_options);
        if (!created_dispatcher.has_value()) {
            SPDLOG_ERROR("{}", created_dispatcher.error().message);
            return EXIT_FAILURE;
        }
        const auto dispatcher = std::move(*created_dispatcher);
        if (startup_interrupted(signals)) {
            return EXIT_SUCCESS;
        }

        // --- Tier 2: port adapters and event loop (loop tears down first) -----
        // `loop` is declared last so it joins offload workers before any port
        // adapter, resolver, or driver shared library is destroyed.
        ipsource::IpSourceAdapter ip_source{http_options};
        CoroStopSignalAdapter stop_signal{signals};
        composition::detail::TracedLoop loop{logging};

        const auto outcome = composition::detail::run_with_driver_gateway(
            loop.get(), driver_catalog, logging.logger(), http_options,
            [&](plugin::DriverGateway& gateway) -> coro::Task<app::MainLoopOutcome> {
                const app::Services services{
                    .resolver = *dispatcher,
                    .ip_source = ip_source,
                    .gateway = gateway,
                    .logger = logging.logger(),
                    .policy = composition::detail::UPDATE_POLICY,
                };
                return app::main_loop(runtime_config, services, gateway, stop_signal);
            });
        return composition::daemon::detail::run_exit_code(outcome);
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
