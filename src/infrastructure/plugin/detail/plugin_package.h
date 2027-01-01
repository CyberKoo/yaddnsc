#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_PLUGIN_PACKAGE_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_PLUGIN_PACKAGE_H

#include <memory>
#include <string>

#include "domain/driver/capabilities.h"

namespace domain {
struct DriverUpdateCommand;
}

namespace support {
class SharedLibrary;
}

namespace plugin {
class DriverSession;
struct SessionDependencies;

/// Host-owned, domain-facing metadata for one validated driver package.
struct PluginDescriptor {
    std::string name;
    std::string version;
    std::string author;
    std::string description;
};

/// An immutable, validated driver image. Catalog and gateway consumers see no
/// raw ABI capability bits or loading state. Concrete packages create their
/// protocol sessions and keep the image alive through every session retirement.
class PluginPackage : public std::enable_shared_from_this<PluginPackage> {
public:
    virtual ~PluginPackage();

    PluginPackage(const PluginPackage&) = delete;
    PluginPackage& operator=(const PluginPackage&) = delete;
    PluginPackage(PluginPackage&&) = delete;
    PluginPackage& operator=(PluginPackage&&) = delete;

    [[nodiscard]] const PluginDescriptor& descriptor() const noexcept { return descriptor_; }

    [[nodiscard]] const domain::DriverCapabilities& capabilities() const noexcept { return capabilities_; }

    [[nodiscard]] const std::string& path() const noexcept;

    [[nodiscard]] virtual bool supports_validate() const noexcept = 0;

    [[nodiscard]] virtual std::unique_ptr<DriverSession> create_update_session(
        domain::DriverUpdateCommand command, std::shared_ptr<const SessionDependencies> dependencies) const = 0;
    [[nodiscard]] virtual std::unique_ptr<DriverSession> create_validation_session(
        std::string driver_param_json, std::shared_ptr<const SessionDependencies> dependencies) const = 0;

protected:
    PluginPackage(std::shared_ptr<support::SharedLibrary> library, PluginDescriptor descriptor,
                  domain::DriverCapabilities capabilities);

private:
    std::shared_ptr<support::SharedLibrary> library_;
    PluginDescriptor descriptor_;
    domain::DriverCapabilities capabilities_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_PLUGIN_PACKAGE_H
