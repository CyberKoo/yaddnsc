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
#include "composition/shared/config_loading.h"
#include "composition/shared/driver_assembly.h"
#include "composition/shared/gateway_host.hpp"
#include "composition/shared/policy.h"
#include "composition/shared/process_logging.h"
#include "composition/shared/traced_loop.h"
#include "coro/loop.h"
#include "coro/task.hpp"
#include "domain/config/runtime_config.h"
#include "infrastructure/config/loader.h"
#include "infrastructure/ip_source/system_network_interfaces.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "infrastructure/plugin/driver_gateway.h"

namespace composition::detail {

int run_config_show(const app::ConfigShowRequest& request) {
    // Intentionally load only the raw DTO; showing configuration needs no runtime validation.
    auto redacted = config::load_redacted_json(request.config_path);
    if (!redacted.has_value()) {
        return cli::present_error(redacted.error().message);
    }
    return cli::present_config_show(*redacted);
}

int run_config_test(const app::ConfigTestRequest& request, const detail::ProcessLogging& logging) {
    using Error = cli::ConfigTestError;

    try {
        auto loaded = detail::load_runtime_config(request.config_path);
        if (!loaded.has_value()) {
            return cli::present_config_test(
                {.quiet = request.quiet,
                 .error = Error{.kind = Error::Kind::VERIFICATION,
                                .messages = detail::collect_config_error_messages(loaded.error())}});
        }
        const auto config = std::move(*loaded);

        auto loaded_catalog = detail::load_catalog(config.drivers);
        if (!loaded_catalog.has_value()) {
            const auto kind = loaded_catalog.error().kind == detail::CatalogLoadError::Kind::PLUGIN
                                  ? Error::Kind::FATAL
                                  : Error::Kind::VERIFICATION;
            std::vector<std::string> messages;
            messages.push_back(std::move(loaded_catalog.error().message));
            return cli::present_config_test(
                {.quiet = request.quiet, .error = Error{.kind = kind, .messages = std::move(messages)}});
        }
        const auto driver_catalog = std::move(*loaded_catalog);

        const ipsource::SystemNetworkInterfaces interfaces;
        if (const auto env = app::validate_environment(config, driver_catalog, interfaces); !env.has_value()) {
            return cli::present_config_test(
                {.quiet = request.quiet,
                 .error = Error{.kind = Error::Kind::VERIFICATION,
                                .messages = detail::collect_config_error_messages(env.error())}});
        }

        // Driver-side driver_params validation through the optional ABI entry:
        // every subdomain's driver_params is checked against its driver's schema
        // so a missing zone_id-style key fails here instead of on the first
        // update. A plugin that does not support validation fails this check:
        // the host cannot confirm the configuration.
        // validate_config runs in the VALIDATE phase, so the plugin cannot
        // reach HTTP and neither a TLS context nor a bootstrap resolver is needed.
        const http::Options http_options{};
        detail::TracedLoop loop{logging};
        auto outcome = detail::run_with_driver_gateway(
            loop.get(), driver_catalog, logging.logger(), http_options,
            [&](plugin::DriverGateway& gateway) -> coro::Task<app::ConfigValidationOutcome> {
                return app::validate_driver_configs(gateway, config, app::ConfigValidationMode::REQUIRE_VALIDATION,
                                                    detail::CONFIG_VALIDATION_BUDGET);
            });

        if (!outcome.rejection.empty()) {
            std::vector<std::string> messages;
            messages.push_back(std::move(outcome.rejection));
            return cli::present_config_test(
                {.quiet = request.quiet,
                 .error = Error{.kind = Error::Kind::VERIFICATION, .messages = std::move(messages)}});
        }
        return cli::present_config_test({.quiet = request.quiet, .error = std::nullopt});
    } catch (const std::exception& e) {
        // Route unexpected exceptions through present_config_test rather than
        // runner.cpp's fallback so `--quiet` stays silent and exit codes match
        // the `config test` contract.
        return cli::present_config_test(
            {.quiet = request.quiet, .error = Error{.kind = Error::Kind::GENERIC, .messages = {e.what()}}});
    }
}

}  // namespace composition::detail
