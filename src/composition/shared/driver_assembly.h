#ifndef YADDNSC_COMPOSITION_SHARED_DRIVER_ASSEMBLY_H
#define YADDNSC_COMPOSITION_SHARED_DRIVER_ASSEMBLY_H

#include <expected>
#include <string>

#include "domain/config/runtime_config.h"
#include "infrastructure/http/types.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "infrastructure/plugin/driver_gateway.h"

namespace composition::detail {

/// Failure returned when assembling a DriverCatalog from config/driver files.
struct CatalogLoadError {
    enum class Kind { CONFIG, PLUGIN };
    Kind kind;
    std::string message;
};

/// Load the configured driver plugins into a DriverCatalog. Call on the main
/// thread before `coro::run`.
[[nodiscard]] std::expected<plugin::DriverCatalog, CatalogLoadError> load_catalog(
    const domain::DriverSettings& settings);

/// Load driver settings from `config_path` and populate a DriverCatalog.
[[nodiscard]] std::expected<plugin::DriverCatalog, CatalogLoadError> load_driver_catalog(
    const std::string& config_path);

/// Shared driver-gateway options for daemon and `config test` sessions.
[[nodiscard]] plugin::DriverGateway::Options make_gateway_options(const http::Options& options);

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_DRIVER_ASSEMBLY_H
