#include "package.h"

#include <exception>
#include <memory>
#include <utility>

#include "infrastructure/plugin/async/cleanup.hpp"
#include "infrastructure/plugin/async/session.h"
#include "infrastructure/plugin/detail/entry_error.hpp"

namespace plugin {

std::shared_ptr<const AsyncPluginPackage> AsyncPluginPackage::create(std::shared_ptr<SharedLibrary> library,
                                                                     PluginDescriptor descriptor,
                                                                     domain::DriverCapabilities capabilities,
                                                                     const detail::AsyncEntryPoints entries) {
    return std::make_shared<const AsyncPluginPackage>(CreateKey{}, std::move(library), std::move(descriptor),
                                                      std::move(capabilities), entries);
}

AsyncPluginPackage::AsyncPluginPackage(CreateKey, std::shared_ptr<SharedLibrary> library, PluginDescriptor descriptor,
                                       domain::DriverCapabilities capabilities, const detail::AsyncEntryPoints entries)
    : PluginPackage(std::move(library), std::move(descriptor), std::move(capabilities)), entries_(entries) {}

std::unique_ptr<DriverSession> AsyncPluginPackage::create_update_session(domain::DriverUpdateCommand command,
                                                                         SessionDependencies dependencies) const {
    auto self = std::static_pointer_cast<const AsyncPluginPackage>(shared_from_this());
    return std::make_unique<AsyncDriverSession>(std::move(self), std::move(command), std::move(dependencies));
}

std::unique_ptr<DriverSession> AsyncPluginPackage::create_validation_session(std::string driver_param_json,
                                                                             SessionDependencies dependencies) const {
    auto self = std::static_pointer_cast<const AsyncPluginPackage>(shared_from_this());
    return std::make_unique<AsyncDriverSession>(std::move(self), std::move(driver_param_json), std::move(dependencies));
}

yaddnsc_status AsyncPluginPackage::async_create(const yaddnsc_async_services& services,
                                                yaddnsc_async_driver** out_driver, yaddnsc_error& out_error) const {
    return detail::invoke_create_entry<yaddnsc_async_driver>(
        entries_.create, [this](yaddnsc_async_driver* driver) noexcept { async_destroy(driver); }, out_driver,
        out_error, descriptor().name, path(), "async create", "driver is not loaded with an async create entry",
        "unknown exception from plugin async_create", "async_create returned OK with a null handle",
        [&] { return entries_.create(&services, out_driver, &out_error); });
}

void AsyncPluginPackage::async_destroy(yaddnsc_async_driver* driver) const noexcept {
    if (driver == nullptr) {
        return;
    }
    if (entries_.destroy == nullptr) {
        fatal_async_cleanup_failure(path(), "module is not loaded with an async destroy entry");
    }
    try {
        entries_.destroy(driver);
    } catch (const std::exception& error) {
        fatal_async_cleanup_failure(path(), error.what());
    } catch (...) {
        fatal_async_cleanup_failure(path(), "destroy threw a non-standard exception");
    }
}

yaddnsc_status AsyncPluginPackage::async_begin(yaddnsc_async_driver* driver, const yaddnsc_update_request& request,
                                               yaddnsc_error& out_error) const {
    return detail::invoke_entry(entries_.begin, "driver is not loaded with an async begin entry",
                                YADDNSC_STATUS_INVALID_ARGUMENT, "unknown exception from plugin async begin", out_error,
                                [&] { return entries_.begin(driver, &request, &out_error); });
}

yaddnsc_status AsyncPluginPackage::async_resume(yaddnsc_async_driver* driver, const yaddnsc_event& event,
                                                yaddnsc_error& out_error) const {
    return detail::invoke_entry(entries_.resume, "driver is not loaded with an async resume entry",
                                YADDNSC_STATUS_INVALID_ARGUMENT, "unknown exception from plugin async resume",
                                out_error, [&] { return entries_.resume(driver, &event, &out_error); });
}

yaddnsc_status AsyncPluginPackage::async_validate(yaddnsc_async_driver* driver, const yaddnsc_string driver_param_json,
                                                  yaddnsc_error& out_error) const {
    return detail::invoke_entry(entries_.validate,
                                "plugin does not export yaddnsc_driver_async_validate; driver_params was not checked",
                                YADDNSC_STATUS_INVALID_CONFIG, "unknown exception from plugin async validate",
                                out_error, [&] { return entries_.validate(driver, driver_param_json, &out_error); });
}

}  // namespace plugin
