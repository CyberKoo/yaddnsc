#include "driver_catalog.h"

#include <algorithm>
#include <expected>
#include <iterator>
#include <string_view>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>
#include <yaddnsc/util/format.hpp>

#include "domain/driver/capabilities.h"
#include "domain/error/error.h"
#include "infrastructure/plugin/detail/plugin_package.h"
#include "infrastructure/plugin/driver_loader.h"
#include "support/fmt.hpp"

namespace plugin {

DriverCatalog::DriverCatalog(std::vector<std::shared_ptr<const PluginPackage>> packages) {
    for (auto& package : packages) {
        register_package(std::move(package));
    }
}

void DriverCatalog::register_package(std::shared_ptr<const PluginPackage> package) {
    const std::string driver_name = package->descriptor().name;
    const std::string path = package->path();
    auto [_, inserted] = modules_.emplace(driver_name, std::move(package));
    if (!inserted) {
        SPDLOG_WARN("Driver '{}' ({}) is already loaded, skipped", driver_name, driver_library_name(path));
        return;
    }

    SPDLOG_DEBUG("Loaded driver '{}' ({})", driver_name, driver_library_name(path));
    [[maybe_unused]] const auto& descriptor = modules_.at(driver_name)->descriptor();
    SPDLOG_TRACE("Driver '{}' ({}), developed by {}, version {}", descriptor.name, descriptor.description,
                 descriptor.author, descriptor.version);
}

std::expected<void, domain::DriverError> DriverCatalog::unload_driver(const std::string_view name) {
    const auto it = modules_.find(name);
    if (it == modules_.end()) {
        return std::unexpected(domain::DriverError{domain::DriverError::Code::NOT_FOUND,
                                                   fmt::format("Driver '{}' is not loaded, cannot unload", name)});
    }
    modules_.erase(it);
    SPDLOG_DEBUG("Unloaded driver '{}'", name);
    return {};
}

std::shared_ptr<const PluginPackage> DriverCatalog::find(const std::string_view name) const {
    if (const auto it = modules_.find(name); it != modules_.end()) {
        return it->second;
    }
    return nullptr;
}

std::vector<std::string> DriverCatalog::loaded_drivers() const {
    std::vector<std::string> loaded_drivers;
    loaded_drivers.reserve(modules_.size());
    std::ranges::transform(modules_, std::back_inserter(loaded_drivers),
                           [](const auto& entry) -> std::string { return entry.first; });
    return loaded_drivers;
}

std::expected<app::DriverDescription, domain::DriverError> DriverCatalog::describe(const std::string_view name) const {
    const auto package = find(name);
    if (!package) {
        return std::unexpected(domain::DriverError{domain::DriverError::Code::NOT_FOUND, {}});
    }
    const auto& descriptor = package->descriptor();
    return app::DriverDescription{
        .name = descriptor.name,
        .version = descriptor.version,
        .author = descriptor.author,
        .description = descriptor.description,
        .capabilities = package->capabilities(),
        .supports_validate = package->supports_validate(),
    };
}

}  // namespace plugin
