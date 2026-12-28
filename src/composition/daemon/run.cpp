#include "run.h"

#include <cstdlib>
#include <exception>
#include <optional>

#include <spdlog/spdlog.h>

#include "application/ports/stop_signal.h"
#include "application/requests.h"
#include "application/services.h"
#include "application/tasks/main_loop.h"
#include "composition/daemon/startup.h"
#include "composition/shared/gateway_host.hpp"
#include "composition/shared/policy.h"
#include "composition/shared/process_logging.h"
#include "composition/shared/traced_loop.h"
#include "coro/stop_signals.h"
#include "coro/task.hpp"
#include "infrastructure/dns/resolver/dispatcher.h"  // IWYU pragma: keep — complete type required for DnsResolverPort conversion
#include "infrastructure/http/connection_pool.h"
#include "infrastructure/ip_source/adapter.h"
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

void checkpoint(const coro::StopSignals& signals) {
    if (signals.requested()) {
        throw StartupInterrupted{};
    }
}

/// Bridge synchronous Tier 1 startup into the coroutine runtime. Owns the
/// post-bootstrap exception boundary so any unhandled defect is logged while
/// ProcessLogging is still active to drain it.
[[nodiscard]] int run_daemon(const app::DaemonRequest& request, const coro::StopSignals& signals,
                             const composition::detail::ProcessLogging& logging) {
    try {
        // --- Tier 1: immutable startup assets (must outlive the event loop) ---
        const auto assets =
            composition::daemon::detail::assemble_startup_assets(request, [&signals] { checkpoint(signals); });
        if (!assets.has_value()) {
            SPDLOG_ERROR("{}", assets.error());
            return EXIT_FAILURE;
        }

        // --- Tier 2: port adapters and event loop (loop tears down first) -----
        // `loop` is declared last so it joins offload workers before any port
        // adapter, connection pool, resolver, or driver shared library is destroyed.
        http::ConnectionPool http_pool{};
        ipsource::IpSourceAdapter ip_source{assets->http_options, &http_pool};
        CoroStopSignalAdapter stop_signal{signals};
        composition::detail::TracedLoop loop{logging};

        const auto outcome = composition::detail::run_with_driver_gateway(
            loop.get(), assets->catalog, logging.logger(), assets->http_options, &http_pool,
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
