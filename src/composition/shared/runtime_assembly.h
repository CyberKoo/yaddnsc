#ifndef YADDNSC_COMPOSITION_SHARED_RUNTIME_ASSEMBLY_H
#define YADDNSC_COMPOSITION_SHARED_RUNTIME_ASSEMBLY_H

#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "application/ports/network_interfaces.h"
#include "domain/config/runtime_config.h"
#include "infrastructure/plugin/driver_catalog.h"

namespace composition::detail {

/// Validated runtime configuration paired with its loaded driver catalog,
/// already verified against the host environment's interfaces and drivers.
struct VerifiedRuntime {
    domain::RuntimeConfig config;
    plugin::DriverCatalog catalog;
};

/// Failure produced while loading config, loading plugins, or verifying the
/// host environment before starting a runtime session.
struct RuntimeAssemblyError {
    enum class Kind { CONFIG_OR_ENV, PLUGIN };
    Kind kind;
    std::vector<std::string> messages;
};

/// Optional cooperative interruption hook invoked before each blocking stage.
using AssemblyCheckpoint = std::function<void()>;

/// Load and statically validate runtime configuration, load the configured
/// driver catalog, and verify host interfaces and driver availability.
/// Call on the main thread before `coro::run`.
[[nodiscard]] std::expected<VerifiedRuntime, RuntimeAssemblyError> assemble_verified_runtime(
    const std::string& config_path, const app::NetworkInterfacesPort& interfaces,
    const AssemblyCheckpoint& checkpoint = {});

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_RUNTIME_ASSEMBLY_H
