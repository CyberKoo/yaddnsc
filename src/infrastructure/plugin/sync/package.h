#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_PACKAGE_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_PACKAGE_H

#include <memory>

#include <yaddnsc/sdk/driver_abi.h>

#include "infrastructure/plugin/detail/entry_points.h"
#include "infrastructure/plugin/detail/plugin_package.h"

namespace plugin {

/// Immutable synchronous protocol package. Always owned through shared_ptr via
/// create() so session leases via shared_from_this() are always valid.
class SyncPluginPackage final : public PluginPackage {
private:
    struct CreateKey {
        explicit CreateKey() = default;
    };

public:
    [[nodiscard]] static std::shared_ptr<const SyncPluginPackage> create(std::shared_ptr<support::SharedLibrary> library,
                                                                         PluginDescriptor descriptor,
                                                                         domain::DriverCapabilities capabilities,
                                                                         detail::SyncEntryPoints entries);

    SyncPluginPackage(CreateKey, std::shared_ptr<support::SharedLibrary> library, PluginDescriptor descriptor,
                      domain::DriverCapabilities capabilities, detail::SyncEntryPoints entries);

    [[nodiscard]] bool supports_validate() const noexcept override { return entries_.validate != nullptr; }

    [[nodiscard]] std::unique_ptr<DriverSession> create_update_session(
        domain::DriverUpdateCommand command, std::shared_ptr<const SessionDependencies> dependencies) const override;
    [[nodiscard]] std::unique_ptr<DriverSession> create_validation_session(
        std::string driver_param_json, std::shared_ptr<const SessionDependencies> dependencies) const override;

    [[nodiscard]] yaddnsc_status create(const yaddnsc_host_services& services, yaddnsc_driver** out_driver,
                                        yaddnsc_error& out_error) const;
    void destroy(yaddnsc_driver* driver) const noexcept;
    [[nodiscard]] yaddnsc_status update(yaddnsc_driver* driver, const yaddnsc_update_request& request,
                                        yaddnsc_error& out_error) const;
    [[nodiscard]] yaddnsc_status validate(yaddnsc_driver* driver, yaddnsc_string driver_param_json,
                                          yaddnsc_error& out_error) const;

private:
    detail::SyncEntryPoints entries_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_PACKAGE_H
