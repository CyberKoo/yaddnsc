#include "config.h"

#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "application/config_validation.h"
#include "application/environment_validator.h"
#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/shared/assembly.h"
#include "coro/run.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "domain/config/runtime_config.h"
#include "infrastructure/config/config_exception.h"
#include "infrastructure/config/loader.h"
#include "infrastructure/ip_source/source/system_network_interfaces.h"
#include "infrastructure/logging/spdlog_logger.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "support/exception.h"

namespace coro {
class Loop;
class Nursery;
}  // namespace coro

namespace Composition::detail {

int run_config_show(const app::ConfigShowRequest& request) {
    // Intentionally load only the raw DTO; showing configuration needs no runtime validation.
    return Cli::present_config_show(Config::load_redacted_json(request.config_path));
}

int run_config_test(const app::ConfigTestRequest& request) {
    using Error = Cli::ConfigTestError;

    try {
        auto loaded = internal::try_load_runtime_config(request.config_path);
        if (!loaded.has_value()) {
            return Cli::present_config_test(
                {.quiet = request.quiet,
                 .error = Error{.kind = Error::Kind::VERIFICATION,
                                .messages = internal::collect_config_error_messages(loaded.error())}});
        }
        const auto config = std::move(*loaded);

        auto driver_catalog = internal::load_catalog(config);
        const ipsource::SystemNetworkInterfaces interfaces;
        if (const auto env = app::validate_environment(config, driver_catalog, interfaces); !env.has_value()) {
            return Cli::present_config_test(
                {.quiet = request.quiet,
                 .error = Error{.kind = Error::Kind::VERIFICATION,
                                .messages = internal::collect_config_error_messages(env.error())}});
        }

        // Driver-side driver_params validation through the optional ABI entry:
        // every subdomain's driver_params is checked against its driver's schema
        // so a missing zone_id-style key fails here instead of on the first
        // update. A plugin that does not support validation fails this check:
        // the host cannot confirm the configuration.
        const logging::SpdlogLogger logger;
        // validate_config runs in the VALIDATE phase, so the plugin cannot
        // reach HTTP and neither a TLS context nor a bootstrap resolver is needed.
        const http::Options http_options{};
        auto loop = internal::make_traced_loop();
        coro::Loop& validation_loop = *loop;
        std::string rejection;
        coro::run(validation_loop,
                  coro::with_nursery(
                      std::unique_ptr<plugin::DriverGateway>{},
                      [&config, &driver_catalog, &logger, &validation_loop, &http_options, &rejection](
                          coro::Nursery& nursery, std::unique_ptr<plugin::DriverGateway>& gateway) -> coro::Task<void> {
                          gateway = internal::make_driver_gateway(driver_catalog, logger, validation_loop, nursery,
                                                                  http_options);
                          // The runner keeps the gateway alive through every bridge child.
                          auto outcome = co_await app::validate_driver_configs(
                              *gateway, config, app::ConfigValidationMode::REQUIRE_VALIDATION,
                              internal::CONFIG_VALIDATION_BUDGET);
                          rejection = std::move(outcome.rejection);
                      },
                      coro::NurseryPolicy::SUPERVISOR));

        if (!rejection.empty()) {
            return Cli::present_config_test(
                {.quiet = request.quiet,
                 .error = Error{.kind = Error::Kind::VERIFICATION, .messages = {std::move(rejection)}}});
        }
        return Cli::present_config_test({.quiet = request.quiet, .error = std::nullopt});
    } catch (const ConfigException& e) {
        return Cli::present_config_test(
            {.quiet = request.quiet, .error = Error{.kind = Error::Kind::VERIFICATION, .messages = {e.what()}}});
    } catch (const YaddnscException& e) {
        return Cli::present_config_test(
            {.quiet = request.quiet, .error = Error{.kind = Error::Kind::FATAL, .messages = {e.what()}}});
    } catch (const std::exception& e) {
        return Cli::present_config_test(
            {.quiet = request.quiet, .error = Error{.kind = Error::Kind::GENERIC, .messages = {e.what()}}});
    }
}

}  // namespace Composition::detail
