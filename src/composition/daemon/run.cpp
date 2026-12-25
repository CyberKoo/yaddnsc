#include "run.h"

#include <cstdlib>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <spdlog/spdlog.h>

#include "application/environment_validator.h"
#include "application/ports/gateway.h"
#include "application/ports/gateway_factory.h"
#include "application/ports/stop_signal.h"
#include "application/requests.h"
#include "application/services.h"
#include "application/tasks/main_loop.h"
#include "composition/shared/assembly.h"
#include "composition/shared/process_logging.h"
#include "coro/run.hpp"
#include "coro/stop_signals.h"
#include "coro/task.hpp"
#include "domain/config/runtime_config.h"
#include "infrastructure/config/config_exception.h"
#include "infrastructure/dns/resolver/resolver_adapter.h"
#include "infrastructure/ip_source/source/adapter.h"
#include "infrastructure/ip_source/source/system_network_interfaces.h"
#include "infrastructure/logging/async_logging.h"
#include "infrastructure/logging/spdlog_logger.h"
#include "infrastructure/plugin/driver_gateway.h"
#include "support/exception.h"

namespace coro {
class Loop;
class Nursery;
}  // namespace coro

namespace Daemon::internal {

int run_exit_code(const app::MainLoopOutcome outcome) noexcept {
    return outcome == app::MainLoopOutcome::GRACEFUL_SHUTDOWN ? EXIT_SUCCESS : EXIT_FAILURE;
}

}  // namespace Daemon::internal

namespace {

class CompositionGatewayFactory final : public app::GatewayFactoryPort {
public:
    CompositionGatewayFactory(const DriverCatalog& catalog, const logging::ExternalLogger& logger, coro::Loop& loop,
                              const http::Options& http_options) noexcept
        : catalog_(catalog), logger_(logger), loop_(loop), http_options_(http_options) {}

    [[nodiscard]] std::unique_ptr<app::GatewayPort> create(coro::Nursery& bridge_nursery) override {
        return Composition::internal::make_driver_gateway(catalog_, logger_, loop_, bridge_nursery, http_options_);
    }

private:
    const DriverCatalog& catalog_;
    const logging::ExternalLogger& logger_;
    coro::Loop& loop_;
    const http::Options& http_options_;
};

class CoroStopSignalAdapter final : public app::StopSignalPort {
public:
    explicit CoroStopSignalAdapter(const coro::StopSignals& signals) noexcept : signals_(signals) {}

    [[nodiscard]] bool stop_requested() const noexcept override { return signals_.requested(); }

    [[nodiscard]] coro::Task<void> wait_for_stop() override { return signals_.wait(); }

private:
    const coro::StopSignals& signals_;
};

int execute(const app::DaemonRequest& request, const coro::StopSignals& signals) {
    try {
        auto runtime_config = Composition::internal::load_runtime_config(request.config_path);
        if (signals.requested()) {
            SPDLOG_INFO("Received signal during startup, shutting down...");
            return EXIT_SUCCESS;
        }

        const logging::SpdlogLogger logger;
        const ipsource::SystemNetworkInterfaces interfaces;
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
        CompositionGatewayFactory gateway_factory{driver_catalog, logger, run_loop, http_options};
        CoroStopSignalAdapter stop_signal{signals};

        const app::RuntimeServices services{
            .resolver = resolver_port,
            .ip_source = ip_source,
            .logger = logger,
            .gateway_factory = gateway_factory,
            .stop_signal = stop_signal,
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

int Daemon::run(const app::DaemonRequest& request, const std::optional<app::LogLevel> log_level) {
    try {
        coro::StopSignals signals;
        return Composition::internal::with_logging(log_level, [&] { return execute(request, signals); });
    } catch (const std::exception& error) {
        SPDLOG_CRITICAL("Unhandled exception. Error: {}", error.what());
        // StopSignals is constructed before with_logging so the async drain
        // thread inherits the signal mask; if setup fails before entering
        // with_logging, shut down logging explicitly before returning.
        logging::shutdown();
        return EXIT_FAILURE;
    }
}
