#include "config.h"

#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "application/config_validation.h"
#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/shared/gateway_host.hpp"
#include "composition/shared/policy.h"
#include "composition/shared/process_logging.h"
#include "composition/shared/runtime_assembly.h"
#include "composition/shared/traced_loop.h"
#include "coro/task.hpp"
#include "infrastructure/config/loader.h"
#include "infrastructure/ip_source/system_network_interfaces.h"
#include "infrastructure/plugin/driver_gateway.h"

namespace composition::detail {
namespace {

[[nodiscard]] cli::ConfigTestOutcome execute_config_test(const app::ConfigTestRequest& request,
                                                         const detail::ProcessLogging& logging) {
    using Error = cli::ConfigTestError;

    try {
        const ipsource::SystemNetworkInterfaces interfaces;
        auto runtime = detail::assemble_verified_runtime(request.config_path, interfaces);
        if (!runtime.has_value()) {
            const auto kind = runtime.error().kind == detail::RuntimeAssemblyError::Kind::PLUGIN
                                  ? Error::Kind::FATAL
                                  : Error::Kind::VERIFICATION;
            return {.quiet = request.quiet,
                    .error = Error{.kind = kind, .messages = std::move(runtime.error().messages)}};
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
            loop.get(), runtime->catalog, logging.logger(), http_options,
            [&](plugin::DriverGateway& gateway) -> coro::Task<app::ConfigValidationOutcome> {
                return app::validate_driver_configs(gateway, runtime->config,
                                                    app::ConfigValidationMode::REQUIRE_VALIDATION,
                                                    detail::CONFIG_VALIDATION_BUDGET);
            });

        if (!outcome.rejection.empty()) {
            std::vector<std::string> messages;
            messages.push_back(std::move(outcome.rejection));
            return {.quiet = request.quiet,
                    .error = Error{.kind = Error::Kind::VERIFICATION, .messages = std::move(messages)}};
        }
        return {.quiet = request.quiet, .error = std::nullopt};
    } catch (const std::exception& e) {
        // Route unexpected exceptions through present_config_test rather than
        // runner.cpp's fallback so `--quiet` stays silent and exit codes match
        // the `config test` contract.
        return {.quiet = request.quiet, .error = Error{.kind = Error::Kind::GENERIC, .messages = {e.what()}}};
    }
}

}  // namespace

int run_config_show(const app::ConfigShowRequest& request) {
    // Intentionally load only the raw DTO; showing configuration needs no runtime validation.
    auto redacted = config::load_file(request.config_path).and_then([](const config::Document& document) {
        return config::redact_json(document);
    });
    if (!redacted.has_value()) {
        return cli::present_error(redacted.error().message);
    }
    return cli::present_config_show(*redacted);
}

int run_config_test(const app::ConfigTestRequest& request, const detail::ProcessLogging& logging) {
    return cli::present_config_test(execute_config_test(request, logging));
}

}  // namespace composition::detail
