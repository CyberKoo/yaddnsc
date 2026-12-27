#include "startup.h"

#include <expected>
#include <string>
#include <utility>

#include "application/requests.h"
#include "composition/shared/network_assembly.h"
#include "composition/shared/runtime_assembly.h"
#include "infrastructure/dns/resolver/dispatcher.h"
#include "infrastructure/ip_source/system_network_interfaces.h"
#include "support/fmt.hpp"

namespace composition::daemon::detail {
namespace {

void invoke_checkpoint(const composition::detail::AssemblyCheckpoint& checkpoint) {
    if (checkpoint) {
        checkpoint();
    }
}

[[nodiscard]] std::string format_runtime_assembly_error(const composition::detail::RuntimeAssemblyError& error) {
    if (error.kind == composition::detail::RuntimeAssemblyError::Kind::PLUGIN) {
        return error.messages.empty() ? std::string{"Failed to load driver plugin"}
                                      : fmt::format("Failed to load driver plugin: {}", error.messages.front());
    }
    return fmt::format("{}", fmt::join(error.messages, "\n"));
}

}  // namespace

std::expected<StartupAssets, std::string> assemble_startup_assets(
    const app::DaemonRequest& request, const composition::detail::AssemblyCheckpoint& checkpoint) {
    const ipsource::SystemNetworkInterfaces interfaces;
    auto runtime = composition::detail::assemble_verified_runtime(request.config_path, interfaces, checkpoint);
    if (!runtime.has_value()) {
        return std::unexpected(format_runtime_assembly_error(runtime.error()));
    }

    invoke_checkpoint(checkpoint);
    auto tls_context = composition::detail::make_default_tls_context();

    invoke_checkpoint(checkpoint);
    auto network = composition::detail::make_shared_network_resources(runtime->config.resolver, std::move(tls_context));
    auto http_options = composition::detail::make_coro_http_options(network);
    auto dispatcher = composition::detail::make_dispatcher(runtime->config.resolver, network);
    if (!dispatcher.has_value()) {
        return std::unexpected(std::move(dispatcher.error().message));
    }

    invoke_checkpoint(checkpoint);
    return StartupAssets{
        .config = std::move(runtime->config),
        .catalog = std::move(runtime->catalog),
        .http_options = std::move(http_options),
        .dispatcher = std::move(*dispatcher),
    };
}

}  // namespace composition::daemon::detail
