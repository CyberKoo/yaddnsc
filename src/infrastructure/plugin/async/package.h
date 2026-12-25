#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_PACKAGE_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_PACKAGE_H

#include <memory>

#include <yaddnsc/sdk/driver_abi.h>

#include "infrastructure/plugin/detail/entry_points.h"
#include "infrastructure/plugin/plugin_package.h"

namespace plugin {

/// Immutable asynchronous protocol package. Always owned through shared_ptr via
/// create() so session leases via shared_from_this() are always valid.
class AsyncPluginPackage final : public PluginPackage {
private:
    struct CreateKey {
        explicit CreateKey() = default;
    };

public:
    [[nodiscard]] static std::shared_ptr<const AsyncPluginPackage> create(std::shared_ptr<SharedLibrary> library,
                                                                          PluginDescriptor descriptor,
                                                                          domain::DriverCapabilities capabilities,
                                                                          detail::AsyncEntryPoints entries);

    AsyncPluginPackage(CreateKey, std::shared_ptr<SharedLibrary> library, PluginDescriptor descriptor,
                       domain::DriverCapabilities capabilities, detail::AsyncEntryPoints entries);

    [[nodiscard]] bool supports_validate() const noexcept override { return entries_.validate != nullptr; }

    [[nodiscard]] std::unique_ptr<DriverSession> create_update_session(domain::DriverUpdateCommand command,
                                                                       SessionDependencies dependencies) const override;
    [[nodiscard]] std::unique_ptr<DriverSession> create_validation_session(
        std::string driver_param_json, SessionDependencies dependencies) const override;

    [[nodiscard]] yaddnsc_status async_create(const yaddnsc_async_services& services, yaddnsc_async_driver** out_driver,
                                              yaddnsc_error& out_error) const;
    void async_destroy(yaddnsc_async_driver* driver) const noexcept;
    [[nodiscard]] yaddnsc_status async_begin(yaddnsc_async_driver* driver, const yaddnsc_update_request& request,
                                             yaddnsc_error& out_error) const;
    [[nodiscard]] yaddnsc_status async_resume(yaddnsc_async_driver* driver, const yaddnsc_event& event,
                                              yaddnsc_error& out_error) const;
    [[nodiscard]] yaddnsc_status async_validate(yaddnsc_async_driver* driver, yaddnsc_string driver_param_json,
                                                yaddnsc_error& out_error) const;

private:
    detail::AsyncEntryPoints entries_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_PACKAGE_H
