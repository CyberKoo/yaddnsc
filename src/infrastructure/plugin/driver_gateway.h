#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DRIVER_GATEWAY_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DRIVER_GATEWAY_H

#include <chrono>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

#include "application/ports/gateway.h"
#include "coro/host.h"
#include "infrastructure/http/types.h"

namespace http {
class ConnectionPool;
}  // namespace http

namespace logging {
class ExternalLogger;
}  // namespace logging

namespace plugin {
class DriverCatalog;
struct SessionDependencies;

/// Application-port adapter over immutable driver packages and their protocol
/// sessions. Capability checks and cycle-level error mapping happen here;
/// protocol and delivery lifecycle live in DriverSession and CycleRunner.
class DriverGateway final : public app::GatewayPort {
public:
    struct Options {
        http::Options http{};
        /// Optional borrowed connection pool; must outlive every session drain.
        http::ConnectionPool* pool{nullptr};
        std::chrono::milliseconds exchange_budget{5000};
    };

    DriverGateway(const DriverCatalog& catalog, const logging::ExternalLogger& logger, coro::LoopPoster poster,
                  coro::NurseryToken cycle_nursery);
    DriverGateway(const DriverCatalog& catalog, const logging::ExternalLogger& logger, coro::LoopPoster poster,
                  coro::NurseryToken cycle_nursery, Options options);

    DriverGateway(const DriverGateway&) = delete;
    DriverGateway& operator=(const DriverGateway&) = delete;
    DriverGateway(DriverGateway&&) = delete;
    DriverGateway& operator=(DriverGateway&&) = delete;
    ~DriverGateway() noexcept override;

    [[nodiscard]] coro::Task<std::expected<void, domain::DriverError>> update(
        std::string driver_name, domain::DriverUpdateCommand command) override;

    [[nodiscard]] bool supports_validate(std::string_view driver_name) const override;
    [[nodiscard]] coro::Task<std::expected<void, domain::DriverError>> validate_config(
        std::string driver_name, std::string driver_param_json) override;

private:
    const DriverCatalog& catalog_;
    coro::NurseryToken cycle_nursery_;
    std::shared_ptr<const SessionDependencies> dependencies_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DRIVER_GATEWAY_H
