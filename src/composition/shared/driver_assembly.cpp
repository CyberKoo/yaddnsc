#include "driver_assembly.h"

#include <chrono>
#include <expected>
#include <string>
#include <utility>

#include <spdlog/spdlog.h>

#include "domain/config/runtime_config.h"
#include "infrastructure/config/loader.h"
#include "infrastructure/http/types.h"
#include "infrastructure/plugin/detail/plugin_package.h"
#include "infrastructure/plugin/driver_catalog.h"
#include "infrastructure/plugin/driver_gateway.h"
#include "infrastructure/plugin/driver_loader.h"

namespace composition::detail {

std::expected<plugin::DriverCatalog, CatalogLoadError> load_catalog(const domain::DriverSettings& settings) {
    auto loaded = plugin::load_drivers(settings);
    if (!loaded) {
        const auto kind = loaded.error().code == plugin::DriverLoadError::Code::INVALID_SETTINGS
                              ? CatalogLoadError::Kind::CONFIG
                              : CatalogLoadError::Kind::PLUGIN;
        return std::unexpected(CatalogLoadError{kind, std::move(loaded.error().message)});
    }

    for (const auto& warning : loaded->warnings) {
        SPDLOG_WARN("{}", warning);
    }
    for (const auto& skipped : loaded->skipped) {
        SPDLOG_WARN("Skipping driver '{}': {}", plugin::driver_library_name(skipped.driver), skipped.message);
    }

    plugin::DriverCatalog catalog{std::move(loaded->packages)};
    const auto drivers = catalog.loaded_drivers();
    if (drivers.empty()) {
        SPDLOG_WARN("No drivers were loaded; DDNS updates will not be performed");
    } else {
        SPDLOG_INFO("Loaded {} driver(s)", drivers.size());
    }
    return catalog;
}

std::expected<plugin::DriverCatalog, CatalogLoadError> load_driver_catalog(const std::string& config_path) {
    auto settings = config::load_driver_settings(config_path);
    if (!settings) {
        return std::unexpected(CatalogLoadError{CatalogLoadError::Kind::CONFIG, std::move(settings.error().message)});
    }
    return load_catalog(*settings);
}

plugin::DriverGateway::Options make_gateway_options(const http::Options& http_options) {
    return {.http = http_options, .exchange_budget = std::chrono::seconds(5)};
}

}  // namespace composition::detail
