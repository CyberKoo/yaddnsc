#include "runtime_assembly.h"

#include <expected>
#include <string>
#include <utility>
#include <vector>

#include "application/environment_validator.h"
#include "application/ports/network_interfaces.h"
#include "composition/shared/config_error_format.h"
#include "composition/shared/config_loading.h"
#include "composition/shared/driver_assembly.h"

namespace composition::detail {

std::expected<VerifiedRuntime, RuntimeAssemblyError> assemble_verified_runtime(
    const std::string& config_path, const app::NetworkInterfacesPort& interfaces,
    const AssemblyCheckpoint& checkpoint) {
    if (checkpoint) {
        checkpoint();
    }
    auto config = load_runtime_config(config_path);
    if (!config.has_value()) {
        return std::unexpected(RuntimeAssemblyError{
            .kind = RuntimeAssemblyError::Kind::CONFIG_OR_ENV,
            .messages = collect_config_error_messages(config.error()),
        });
    }

    if (checkpoint) {
        checkpoint();
    }
    auto catalog = load_catalog(config->drivers);
    if (!catalog.has_value()) {
        const auto kind = catalog.error().kind == CatalogLoadError::Kind::PLUGIN
                              ? RuntimeAssemblyError::Kind::PLUGIN
                              : RuntimeAssemblyError::Kind::CONFIG_OR_ENV;
        std::vector<std::string> messages;
        messages.push_back(std::move(catalog.error().message));
        return std::unexpected(RuntimeAssemblyError{.kind = kind, .messages = std::move(messages)});
    }

    if (checkpoint) {
        checkpoint();
    }
    if (const auto env = app::validate_environment(*config, *catalog, interfaces); !env.has_value()) {
        return std::unexpected(RuntimeAssemblyError{
            .kind = RuntimeAssemblyError::Kind::CONFIG_OR_ENV,
            .messages = collect_config_error_messages(env.error()),
        });
    }

    return VerifiedRuntime{
        .config = std::move(*config),
        .catalog = std::move(*catalog),
    };
}

}  // namespace composition::detail
