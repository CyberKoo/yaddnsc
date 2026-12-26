#ifndef YADDNSC_COMPOSITION_SHARED_ASSEMBLY_H
#define YADDNSC_COMPOSITION_SHARED_ASSEMBLY_H

#include <chrono>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "application/services.h"
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"
#include "infrastructure/dns/endpoint/policy.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/tls/context.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "infrastructure/plugin/driver_gateway.h"

#include "min_update_interval.h"

namespace dns {
class Dispatcher;
}  // namespace dns

namespace coro {
class Loop;
class Nursery;
}  // namespace coro

namespace logging {
class ExternalLogger;
}  // namespace logging

namespace composition::detail {

/// Failure returned when assembling a plugin::DriverCatalog from config/driver files.
struct CatalogLoadError {
    enum class Kind { CONFIG, PLUGIN };
    Kind kind;
    std::string message;
};

/// Production defaults shared by the command assembly paths.
inline constexpr dns::Policy DNS_POLICY{};
/// Per-record budget for one driver's configuration validation. Injected, not
/// defaulted downstream, so daemon and `config test` apply the same deadline to
/// the same plugin call.
inline constexpr std::chrono::milliseconds CONFIG_VALIDATION_BUDGET{5000};
inline constexpr std::chrono::milliseconds STARTUP_JITTER_BUDGET{5000};
inline constexpr std::chrono::seconds DNS_DIAGNOSTIC_BUDGET{30};
inline constexpr app::UpdatePolicy UPDATE_POLICY{
    .driver_validation_budget = CONFIG_VALIDATION_BUDGET,
    .max_startup_jitter = STARTUP_JITTER_BUDGET,
    .min_update_interval = std::chrono::seconds{YADDNSC_MIN_UPDATE_INTERVAL},
};
/// Internal startup helpers; call on the main thread before coro::run.
/// Configuration and loader failures return error values; allocation defects propagate.
[[nodiscard]] std::expected<domain::RuntimeConfig, std::vector<domain::ConfigError>> load_runtime_config(
    const std::string& path);
[[nodiscard]] std::expected<domain::ResolverSettings, std::vector<domain::ConfigError>> load_resolver_config(
    const std::string& path);
[[nodiscard]] std::expected<plugin::DriverCatalog, CatalogLoadError> load_driver_catalog(const std::string& path);
[[nodiscard]] std::expected<plugin::DriverCatalog, CatalogLoadError> load_catalog(
    const domain::DriverSettings& settings);
[[nodiscard]] std::expected<plugin::DriverCatalog, CatalogLoadError> load_catalog(const domain::RuntimeConfig& config);
[[nodiscard]] std::vector<std::string> collect_config_error_messages(std::span<const domain::ConfigError> errors);
[[nodiscard]] std::string format_config_errors(std::span<const domain::ConfigError> errors);
[[nodiscard]] std::shared_ptr<const net::TlsContext> make_default_tls_context();
[[nodiscard]] http::Options make_coro_http_options(const domain::ResolverSettings& resolver,
                                                   std::shared_ptr<const net::TlsContext> tls_context);
[[nodiscard]] plugin::DriverGateway::Options make_gateway_options(const http::Options& options);
/// The single dispatcher recipe: DNS_POLICY, the shared trust context, and
/// factory rejections returned as a ConfigError so drift from static validation
/// stays a configuration failure.
[[nodiscard]] std::expected<std::unique_ptr<dns::Dispatcher>, domain::ConfigError> make_dispatcher(
    const domain::ResolverSettings& resolver, const http::Options& http_options);
/// A run loop with trace diagnostics already wired; the caller owns it until
/// coro::run returns.
[[nodiscard]] std::unique_ptr<coro::Loop> make_traced_loop();
/// The single driver-gateway recipe: one catalog, one logger, one loop and the
/// shared HTTP policy. `cycle_nursery` owns the gateway's cycle children, so
/// the returned owner must live at least as long as that nursery.
[[nodiscard]] std::unique_ptr<plugin::DriverGateway> make_driver_gateway(const plugin::DriverCatalog& catalog,
                                                                         const logging::ExternalLogger& logger,
                                                                         coro::Loop& loop, coro::Nursery& cycle_nursery,
                                                                         const http::Options& http_options);
}  // namespace composition::detail
#endif  // YADDNSC_COMPOSITION_SHARED_ASSEMBLY_H
