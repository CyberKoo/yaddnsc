#include "package.h"

#include <exception>
#include <memory>
#include <utility>

#include <spdlog/spdlog.h>

#include "infrastructure/plugin/detail/entry_error.hpp"
#include "infrastructure/plugin/sync/session.h"

namespace plugin {

std::shared_ptr<const SyncPluginPackage> SyncPluginPackage::create(std::shared_ptr<SharedLibrary> library,
                                                                   PluginDescriptor descriptor,
                                                                   domain::DriverCapabilities capabilities,
                                                                   const detail::SyncEntryPoints entries) {
    return std::make_shared<const SyncPluginPackage>(CreateKey{}, std::move(library), std::move(descriptor),
                                                     std::move(capabilities), entries);
}

SyncPluginPackage::SyncPluginPackage(CreateKey, std::shared_ptr<SharedLibrary> library, PluginDescriptor descriptor,
                                     domain::DriverCapabilities capabilities, const detail::SyncEntryPoints entries)
    : PluginPackage(std::move(library), std::move(descriptor), std::move(capabilities)), entries_(entries) {}

std::unique_ptr<DriverSession> SyncPluginPackage::create_update_session(domain::DriverUpdateCommand command,
                                                                        SessionDependencies dependencies) const {
    auto self = std::static_pointer_cast<const SyncPluginPackage>(shared_from_this());
    return std::make_unique<SyncDriverSession>(std::move(self), std::move(command), std::move(dependencies));
}

std::unique_ptr<DriverSession> SyncPluginPackage::create_validation_session(std::string driver_param_json,
                                                                            SessionDependencies dependencies) const {
    auto self = std::static_pointer_cast<const SyncPluginPackage>(shared_from_this());
    return std::make_unique<SyncDriverSession>(std::move(self), std::move(driver_param_json), std::move(dependencies));
}

yaddnsc_status SyncPluginPackage::create(const yaddnsc_host_services& services, yaddnsc_driver** out_driver,
                                         yaddnsc_error& out_error) const {
    return detail::invoke_create_entry<yaddnsc_driver>(
        entries_.create, [this](yaddnsc_driver* driver) noexcept { destroy(driver); }, out_driver, out_error,
        descriptor().name, path(), "create", "driver is not loaded with a sync create entry",
        "unknown exception from plugin create", "create returned OK with a null handle",
        [&] { return entries_.create(&services, out_driver, &out_error); });
}

void SyncPluginPackage::destroy(yaddnsc_driver* driver) const noexcept {
    if (driver == nullptr) {
        return;
    }
    if (entries_.destroy == nullptr) {
        try {
            SPDLOG_ERROR("Driver '{}' has no sync destroy entry; sync destroy was not called", path());
        } catch (...) {
        }
        return;
    }
    try {
        entries_.destroy(driver);
    } catch (const std::exception& error) {
        try {
            SPDLOG_ERROR("Driver '{}' threw during destroy: {}", path(), error.what());
        } catch (...) {
        }
    } catch (...) {
        try {
            SPDLOG_ERROR("Driver '{}' threw an unknown exception during destroy", path());
        } catch (...) {
        }
    }
}

yaddnsc_status SyncPluginPackage::update(yaddnsc_driver* driver, const yaddnsc_update_request& request,
                                         yaddnsc_error& out_error) const {
    return detail::invoke_entry(entries_.update, "driver is not loaded with a sync update entry",
                                YADDNSC_STATUS_INVALID_ARGUMENT, "unknown exception from plugin update", out_error,
                                [&] { return entries_.update(driver, &request, &out_error); });
}

yaddnsc_status SyncPluginPackage::validate(yaddnsc_driver* driver, const yaddnsc_string driver_param_json,
                                           yaddnsc_error& out_error) const {
    return detail::invoke_entry(entries_.validate,
                                "plugin does not export yaddnsc_driver_validate; driver_params was not checked",
                                YADDNSC_STATUS_INVALID_CONFIG, "unknown exception from plugin validate", out_error,
                                [&] { return entries_.validate(driver, driver_param_json, &out_error); });
}

}  // namespace plugin
