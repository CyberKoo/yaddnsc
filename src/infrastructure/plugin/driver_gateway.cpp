#include "driver_gateway.h"

#include <chrono>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <concepts>

#include <spdlog/spdlog.h>
#include <yaddnsc/util/format.hpp>

#include "coro/scope.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/error.h"
#include "domain/update/driver_update_command.h"
#include "infrastructure/plugin/detail/cycle_runner.h"
#include "infrastructure/plugin/detail/plugin_package.h"
#include "infrastructure/plugin/detail/session_dependencies.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "infrastructure/plugin/sync/bridge.h"
#include "support/fmt.hpp"

namespace plugin {
namespace {

[[nodiscard]] domain::DriverError unsupported_record(std::string_view driver_name,
                                                     const domain::RecordKind record_kind) {
    const auto text = domain::record_kind_to_str(record_kind);
    auto message =
        record_kind == domain::RecordKind::A || record_kind == domain::RecordKind::AAAA
            ? fmt::format("Driver '{}' does not support record type {} (missing capability {})", driver_name, text,
                          text)
            : fmt::format("Driver '{}' does not support record type {} (no v1 capability)", driver_name, text);
    return {domain::DriverError::Code::UPDATE_FAILED, std::move(message), std::chrono::seconds{0}};
}

[[nodiscard]] std::expected<std::shared_ptr<const PluginPackage>, domain::DriverError> lookup_package(
    const DriverCatalog& catalog, const std::string_view driver_name) {
    if (auto package = catalog.find(driver_name); package != nullptr) {
        return package;
    }
    return std::unexpected(domain::DriverError{domain::DriverError::Code::NOT_FOUND,
                                               fmt::format("Driver '{}' is not loaded", driver_name)});
}

[[nodiscard]] coro::Task<std::expected<void, domain::DriverError>> fail_immediately(domain::DriverError error) {
    co_return std::unexpected(std::move(error));
}

/// Run a single driver session directly inside the returned Task's coroutine
/// frame so CycleRunner preserves the caller's cancellation and scheduling
/// semantics without introducing an extra Task layer.
template<typename OnPluginCancelled>
    requires std::invocable<OnPluginCancelled&> &&
             std::convertible_to<std::invoke_result_t<OnPluginCancelled&>, domain::DriverError>
[[nodiscard]] coro::Task<std::expected<void, domain::DriverError>> run_session(std::unique_ptr<DriverSession> session,
                                                                               coro::NurseryToken cycle_nursery,
                                                                               OnPluginCancelled on_plugin_cancelled) {
    auto& scope = co_await coro::current_scope();
    CycleRunner runner{scope, std::move(session), cycle_nursery};
    co_await runner.wait_ready();
    auto outcome = runner.take_result();
    if (outcome.plugin_cancelled) {
        co_return std::unexpected(on_plugin_cancelled());
    }
    co_return std::move(outcome.result);
}

}  // namespace

DriverGateway::DriverGateway(const DriverCatalog& catalog, const logging::ExternalLogger& logger,
                             const coro::LoopPoster poster, coro::NurseryToken cycle_nursery)
    : DriverGateway(catalog, logger, poster, std::move(cycle_nursery), Options{}) {}

DriverGateway::DriverGateway(const DriverCatalog& catalog, const logging::ExternalLogger& logger,
                             const coro::LoopPoster poster, coro::NurseryToken cycle_nursery, Options options)
    : catalog_(catalog), cycle_nursery_(std::move(cycle_nursery)) {
    auto shared_http = std::make_shared<const http::Options>(std::move(options.http));
    auto shared_bridge = std::make_shared<Bridge>(poster, shared_http, options.exchange_budget, options.pool);
    dependencies_ = std::make_shared<const SessionDependencies>(SessionDependencies{
        BorrowedHost{logger, options.pool}, std::move(shared_http), options.exchange_budget, std::move(shared_bridge)});
}

DriverGateway::~DriverGateway() noexcept = default;

coro::Task<std::expected<void, domain::DriverError>> DriverGateway::update(std::string driver_name,
                                                                           domain::DriverUpdateCommand command) {
    auto package = lookup_package(catalog_, driver_name);
    if (!package.has_value()) {
        return fail_immediately(std::move(package.error()));
    }
    if (!(*package)->capabilities().supports(command.record_kind)) {
        return fail_immediately(unsupported_record(driver_name, command.record_kind));
    }

    std::string fqdn = command.fqdn;
    auto session = (*package)->create_update_session(std::move(command), dependencies_);
    return run_session(
        std::move(session), cycle_nursery_, [driver_name = std::move(driver_name), fqdn = std::move(fqdn)]() {
            SPDLOG_WARN(R"(Driver '{}' reported cancellation for "{}"; the cycle fails and retries on schedule)",
                        driver_name, fqdn);
            return domain::DriverError{domain::DriverError::Code::UPDATE_FAILED,
                                       fmt::format("Driver '{}' reported cancellation for {}", driver_name, fqdn),
                                       std::chrono::seconds{0}};
        });
}

bool DriverGateway::supports_validate(const std::string_view driver_name) const {
    const auto package = catalog_.find(driver_name);
    return package != nullptr && package->supports_validate();
}

coro::Task<std::expected<void, domain::DriverError>> DriverGateway::validate_config(std::string driver_name,
                                                                                    std::string driver_param_json) {
    auto package = lookup_package(catalog_, driver_name);
    if (!package.has_value()) {
        return fail_immediately(std::move(package.error()));
    }
    if (!(*package)->supports_validate()) {
        return fail_immediately(domain::DriverError{
            domain::DriverError::Code::UNKNOWN,
            fmt::format("Driver '{}' does not support configuration validation; its configuration was not checked",
                        driver_name),
            std::chrono::seconds{0}});
    }

    auto session = (*package)->create_validation_session(std::move(driver_param_json), dependencies_);
    return run_session(std::move(session), cycle_nursery_, [driver_name = std::move(driver_name)]() {
        return domain::DriverError{
            domain::DriverError::Code::UNKNOWN,
            fmt::format("Driver '{}' reported cancellation during configuration validation", driver_name),
            std::chrono::seconds{0}};
    });
}

}  // namespace plugin
