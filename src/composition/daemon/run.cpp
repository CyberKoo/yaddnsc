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
#include "composition/shared/assembly.h"
#include "composition/shared/gateway_host.hpp"
#include "composition/shared/process_logging.h"
#include "coro/stop_signals.h"
#include "coro/task.hpp"
#include "domain/config/runtime_config.h"
#include "infrastructure/dns/resolver/dispatcher.h"
#include "infrastructure/http/types.h"
#include "infrastructure/ip_source/source/adapter.h"
#include "infrastructure/ip_source/source/system_network_interfaces.h"
#include "infrastructure/logging/spdlog_logger.h"
#include "infrastructure/network/tls/context.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "infrastructure/plugin/driver_gateway.h"

namespace coro {
class Loop;
}  // namespace coro

namespace Daemon::internal {

int run_exit_code(const app::MainLoopOutcome outcome) noexcept {
    return outcome == app::MainLoopOutcome::GRACEFUL_SHUTDOWN ? EXIT_SUCCESS : EXIT_FAILURE;
}

}  // namespace Daemon::internal

namespace {

class CoroStopSignalAdapter final : public app::StopSignalPort {
public:
    explicit CoroStopSignalAdapter(const coro::StopSignals& signals) noexcept : signals_(signals) {}

    [[nodiscard]] bool stop_requested() const noexcept override { return signals_.requested(); }

    [[nodiscard]] coro::Task<void> wait_for_stop() override { return signals_.wait(); }

private:
    const coro::StopSignals& signals_;
};

struct DaemonAssembly {
    domain::RuntimeConfig runtime;
    DriverCatalog driver_catalog;
    std::shared_ptr<const net::TlsContext> tls_context;
    http::Options http_options;
    std::unique_ptr<dns::Dispatcher> dispatcher;
    std::unique_ptr<coro::Loop> loop;
};

[[nodiscard]] bool startup_interrupted(const coro::StopSignals& signals) {
    if (!signals.requested()) {
        return false;
    }
    SPDLOG_INFO("Received stop signal during startup, shutting down...");
    return true;
}

/// Perform blocking startup work (config, plugins, environment, TLS, DNS, loop)
/// before entering the coroutine runtime. Returns an exit code on early stop
/// or configuration/plugin/environment rejection.
[[nodiscard]] std::expected<DaemonAssembly, int> prepare_daemon(const app::DaemonRequest& request,
                                                                const coro::StopSignals& signals) {
    auto runtime_config = Composition::internal::load_runtime_config(request.config_path);
    if (!runtime_config.has_value()) {
        SPDLOG_ERROR("{}", Composition::internal::format_config_errors(runtime_config.error()));
        return std::unexpected(EXIT_FAILURE);
    }
    if (startup_interrupted(signals)) {
        return std::unexpected(EXIT_SUCCESS);
    }

    auto driver_catalog = Composition::internal::load_catalog(*runtime_config);
    if (!driver_catalog.has_value()) {
        if (driver_catalog.error().kind == Composition::internal::CatalogLoadError::Kind::PLUGIN) {
            SPDLOG_ERROR("Failed to load driver plugin: {}", driver_catalog.error().message);
        } else {
            SPDLOG_ERROR("{}", driver_catalog.error().message);
        }
        return std::unexpected(EXIT_FAILURE);
    }
    if (startup_interrupted(signals)) {
        return std::unexpected(EXIT_SUCCESS);
    }

    const ipsource::SystemNetworkInterfaces interfaces;
    if (const auto env = app::validate_environment(*runtime_config, *driver_catalog, interfaces); !env.has_value()) {
        SPDLOG_ERROR("{}", Composition::internal::format_config_errors(env.error()));
        return std::unexpected(EXIT_FAILURE);
    }

    auto tls_context = Composition::internal::make_default_tls_context();
    if (startup_interrupted(signals)) {
        return std::unexpected(EXIT_SUCCESS);
    }

    auto http_options = Composition::internal::make_coro_http_options(runtime_config->resolver, tls_context);
    auto dispatcher = Composition::internal::make_dispatcher(runtime_config->resolver, http_options);
    if (!dispatcher.has_value()) {
        SPDLOG_ERROR("{}", dispatcher.error().message);
        return std::unexpected(EXIT_FAILURE);
    }
    auto loop = Composition::internal::make_traced_loop();

    return DaemonAssembly{
        .runtime = std::move(*runtime_config),
        .driver_catalog = std::move(*driver_catalog),
        .tls_context = std::move(tls_context),
        .http_options = std::move(http_options),
        .dispatcher = std::move(*dispatcher),
        .loop = std::move(loop),
    };
}

int run_daemon(const app::DaemonRequest& request, const coro::StopSignals& signals) {
    auto prepared = prepare_daemon(request, signals);
    if (!prepared.has_value()) {
        return prepared.error();
    }

    auto& assembly = *prepared;
    const logging::SpdlogLogger logger;
    ipsource::IpSourceAdapter ip_source{assembly.http_options};
    CoroStopSignalAdapter stop_signal{signals};

    auto outcome = app::MainLoopOutcome::CONFIGURATION_REJECTED;
    Composition::internal::run_with_driver_gateway(
        *assembly.loop, assembly.driver_catalog, logger, assembly.http_options,
        [&](plugin::DriverGateway& gateway) -> coro::Task<void> {
            const app::Services services{
                .resolver = *assembly.dispatcher,
                .ip_source = ip_source,
                .gateway = gateway,
                .logger = logger,
                .policy = Composition::internal::UPDATE_POLICY,
            };
            outcome = co_await app::main_loop(assembly.runtime, services, gateway, stop_signal);
        });
    return Daemon::internal::run_exit_code(outcome);
}

}  // namespace

int Daemon::run(const app::DaemonRequest& request, const std::optional<app::LogLevel> log_level) {
    try {
        // StopSignals must be constructed before ProcessLogging so the async
        // drain thread inherits the signal mask.
        const coro::StopSignals signals;
        const Composition::internal::ProcessLogging logging{log_level.value_or(app::LogLevel::INFO)};
        try {
            return run_daemon(request, signals);
        } catch (const std::exception& e) {
            SPDLOG_CRITICAL("Unhandled exception: {}", e.what());
        }
        return EXIT_FAILURE;
    } catch (const std::exception& error) {
        Composition::internal::report_bootstrap_failure(error);
        return EXIT_FAILURE;
    }
}
