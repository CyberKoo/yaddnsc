#include "run.h"

#include <cstdlib>
#include <exception>
#include <expected>
#include <functional>  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <spdlog/spdlog.h>

#include "application/environment_validator.h"
#include "application/ports/gateway.h"  // IWYU pragma: keep — make_gateway yields std::unique_ptr<GatewayPort>; clangd sees no spelled use
#include "application/requests.h"
#include "application/services.h"
#include "application/tasks/main_loop.h"
#include "composition/shared/assembly.h"
#include "composition/shared/process_logging.hpp"
#include "coro/run.hpp"
#include "coro/stop_signals.h"
#include "coro/task.hpp"
#include "domain/config/dns_config.h"  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include "infrastructure/config/config_exception.h"
#include "infrastructure/dns/resolver_adapter.h"
#include "infrastructure/http/types.h"  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include "infrastructure/ip_source/adapter.h"
#include "infrastructure/ip_source/system_network_interfaces.h"
#include "infrastructure/logging/async_logging.h"
#include "infrastructure/logging/level_mapping.h"
#include "infrastructure/logging/spdlog_logger.h"
#include "infrastructure/plugin/driver_catalog.h"  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include "infrastructure/plugin/driver_gateway.h"
#include "support/exception.h"

namespace coro {
class Loop;
class Nursery;
}  // namespace coro

namespace Daemon::internal {

int run_exit_code(const app::MainLoopOutcome outcome) noexcept {
    return outcome == app::MainLoopOutcome::GracefulShutdown ? EXIT_SUCCESS : EXIT_FAILURE;
}

}  // namespace Daemon::internal

namespace {

[[nodiscard]] std::optional<spdlog::level::level_enum> daemon_log_level(const app::DaemonRequest& request) noexcept {
    if (request.log_level.has_value()) {
        return logging::to_spdlog_level(*request.log_level);
    }
    return std::nullopt;
}

int execute(const app::DaemonRequest& request, const coro::StopSignals& signals) {
    try {
        auto runtime_config = Composition::internal::load_runtime_config(request.config_path);
        if (signals.requested()) {
            SPDLOG_INFO("Received signal during startup, shutting down...");
            return EXIT_SUCCESS;
        }

        const SpdlogLogger logger;
        const SystemNetworkInterfaces interfaces;
        const auto runtime = std::make_shared<const domain::RuntimeConfig>(std::move(runtime_config));
        auto driver_catalog = Composition::internal::load_catalog(*runtime);
        if (signals.requested()) {
            SPDLOG_INFO("Received signal during startup, shutting down...");
            return EXIT_SUCCESS;
        }

        if (const auto env = app::validate_environment(*runtime, driver_catalog, interfaces); !env.has_value()) {
            SPDLOG_CRITICAL("{}", Composition::internal::format_config_errors(env.error()));
            return EXIT_FAILURE;
        }

        const auto tls_context = Composition::internal::make_default_tls_context();
        if (signals.requested()) {
            SPDLOG_INFO("Received signal during startup, shutting down...");
            return EXIT_SUCCESS;
        }
        const auto http_options = Composition::internal::make_coro_http_options(runtime->resolver, tls_context);
        const auto dispatcher = Composition::internal::make_dispatcher(runtime->resolver, tls_context);
        dns::DispatcherResolverPort resolver_port{*dispatcher};
        ipsource::IpSourceAdapter ip_source{http_options};

        auto loop = Composition::internal::make_traced_loop();
        coro::Loop& run_loop = *loop;

        const app::RuntimeServices services{
            .resolver = resolver_port,
            .ip_source = ip_source,
            .logger = logger,
            .make_gateway = [&driver_catalog, &logger, &run_loop,
                             &http_options](coro::Nursery& group) -> std::unique_ptr<app::GatewayPort> {
                return Composition::internal::make_driver_gateway(driver_catalog, logger, run_loop, group,
                                                                  http_options);
            },
            .stop_requested = [&signals] { return signals.requested(); },
            .wait_for_stop = [&signals] { return signals.wait(); },
            .policy = Composition::internal::UPDATE_POLICY,
        };
        return Daemon::internal::run_exit_code(coro::run(run_loop, app::main_loop(runtime, services)));
    } catch (const ConfigException& e) {
        SPDLOG_CRITICAL("{}", e.what());
        return EXIT_FAILURE;
    } catch (const YaddnscException& e) {
        SPDLOG_CRITICAL("Fatal error {}: {}", e.get_name(), e.what());
        return EXIT_FAILURE;
    }
}

}  // namespace

int Daemon::run(const app::DaemonRequest& request) {
    try {
        coro::StopSignals signals;
        return Composition::internal::with_logging(daemon_log_level(request),
                                                   [&] { return execute(request, signals); });
    } catch (const std::exception& error) {
        SPDLOG_CRITICAL("Unhandled exception. Error: {}", error.what());
        logging::shutdown();
        return EXIT_FAILURE;
    }
}
