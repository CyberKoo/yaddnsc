#include "commands.h"

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "application/diagnostics.h"
#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/shared/driver_assembly.h"
#include "domain/error/error.h"
#include "infrastructure/config/loader.h"
#include "infrastructure/http/h2_runtime.h"
#include "infrastructure/ip_source/system_network_interfaces.h"
#include "infrastructure/plugin/driver_catalog.h"

namespace composition::detail {
namespace {

[[nodiscard]] std::expected<plugin::DriverCatalog, CatalogLoadError> load_driver_catalog(
    const std::string& config_path) {
    return config::load_file(config_path)
        .transform_error([](domain::ConfigError error) {
            return CatalogLoadError{CatalogLoadError::Kind::CONFIG, std::move(error.message)};
        })
        .and_then(
            [](const config::Document& document) { return load_catalog(config::extract_driver_settings(document)); });
}

}  // namespace

int run_driver_list(const app::DriverListRequest& request) {
    auto catalog = load_driver_catalog(request.config_path);
    if (!catalog.has_value()) {
        return cli::present_error(catalog.error().message);
    }
    return cli::present_driver_list(app::list_drivers(*catalog));
}

int run_driver_info(const app::DriverInfoRequest& request) {
    auto catalog = load_driver_catalog(request.config_path);
    if (!catalog.has_value()) {
        return cli::present_error(catalog.error().message);
    }
    return cli::present_driver_info(request.name, catalog->describe(request.name));
}

int run_interface_list(const app::InterfaceListRequest&) {
    const ipsource::SystemNetworkInterfaces interfaces;
    return cli::present_interface_list(interfaces.list());
}

int run_interface_ip(const app::InterfaceIpRequest& request) {
    const ipsource::SystemNetworkInterfaces interfaces;
    return cli::present_interface_ip(request.name, interfaces.addresses(request.name));
}

int run_info(const app::InfoRequest&) {
    const auto h2 = http::H2Runtime::load_default();
    return cli::present_info(h2 ? std::optional<std::string_view>{h2->version()} : std::nullopt);
}

}  // namespace composition::detail
