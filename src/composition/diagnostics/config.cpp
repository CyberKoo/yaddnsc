#include "config.h"

#include <coroutine>  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include <exception>
#include <memory>
#include <optional>

#include "application/config_validation.h"
#include "application/environment_validator.h"
#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/shared/assembly.h"
#include "coro/run.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "domain/config/dns_config.h"  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include "infrastructure/config/config.h"
#include "infrastructure/config/config_exception.h"
#include "infrastructure/config/redaction.h"
#include "infrastructure/ip_source/system_network_interfaces.h"
#include "infrastructure/logging/spdlog_logger.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "infrastructure/plugin/driver_gateway.h"  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include "support/exception.h"

namespace coro {
class Loop;
class Nursery;
}  // namespace coro

namespace Composition::detail {

int run_config_show(const app::ConfigShowRequest& request) {
    // Intentionally load only the raw DTO; showing configuration needs no runtime validation.
    return Cli::present_config_show(Config::redacted_json(Config::load_config(request.config_path)));
}

int run_config_test(const app::ConfigTestRequest& request) {
    using Error = Cli::ConfigTestError;

    try {
        const auto config = internal::load_runtime_config(request.config_path);

        auto driver_catalog = internal::load_catalog(config);
        const SystemNetworkInterfaces interfaces;
        if (const auto env = app::validate_environment(config, driver_catalog, interfaces); !env.has_value()) {
            return Cli::present_config_test({.quiet = request.quiet,
                                             .error = Error{.kind = Error::Kind::VERIFICATION,
                                                            .message = internal::format_config_errors(env.error())}});
        }

        // Driver-side driver_params validation through the OPTIONAL ABI
        // entry: every subdomain's driver_params is checked against its
        // driver's schema so a missing zone_id-style key fails here
        // instead of on the first update. A plugin that does not export
        // yaddnsc_driver_validate fails this check: the host cannot confirm
        // the configuration. The plugin can still be loaded for updates.
        // The coroutine gateway needs a loop and a bridge group, so the check
        // runs in a one-shot loop whose group owns the bridge coroutines.
        const SpdlogLogger logger;
        // validate_config runs in the VALIDATE phase, so the plugin cannot
        // reach http_exchange here and no TLS context is needed.
        const auto http_options = internal::make_coro_http_options(config.resolver, nullptr);
        auto loop = internal::make_traced_loop();
        coro::Loop& validation_loop = *loop;
        coro::run(validation_loop,
                  coro::with_nursery(
                      std::unique_ptr<plugin::DriverGateway>{},
                      [&config, &driver_catalog, &logger, &validation_loop, &http_options](
                          coro::Nursery& nursery, std::unique_ptr<plugin::DriverGateway>& gateway) -> coro::Task<void> {
                          gateway = internal::make_driver_gateway(driver_catalog, logger, validation_loop, nursery,
                                                                  http_options);
                          // The runner keeps the gateway alive through every bridge child.
                          const auto outcome = co_await app::validate_driver_configs(
                              *gateway, config, app::ConfigValidationMode::REQUIRE_VALIDATION,
                              internal::CONFIG_VALIDATION_BUDGET);
                          if (!outcome.rejection.empty()) {
                              throw ConfigException(outcome.rejection);
                          }
                      },
                      coro::NurseryPolicy::SUPERVISOR));

        return Cli::present_config_test({.quiet = request.quiet, .error = std::nullopt});
    } catch (const ConfigException& e) {
        return Cli::present_config_test(
            {.quiet = request.quiet, .error = Error{.kind = Error::Kind::VERIFICATION, .message = e.what()}});
    } catch (const YaddnscException& e) {
        return Cli::present_config_test(
            {.quiet = request.quiet, .error = Error{.kind = Error::Kind::FATAL, .message = e.what()}});
    } catch (const std::exception& e) {
        return Cli::present_config_test(
            {.quiet = request.quiet, .error = Error{.kind = Error::Kind::GENERIC, .message = e.what()}});
    }
}

}  // namespace Composition::detail
