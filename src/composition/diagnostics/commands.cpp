#include "commands.h"

#include "application/diagnostics.h"
#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/shared/assembly.h"
#include "infrastructure/ip_source/system_network_interfaces.h"
#include "infrastructure/plugin/driver_catalog.h"

namespace composition::detail {

int run_driver_list(const app::DriverListRequest& request) {
    auto catalog = detail::load_driver_catalog(request.config_path);
    if (!catalog.has_value()) {
        return cli::present_error(catalog.error().message);
    }
    return cli::present_driver_list(app::list_drivers(*catalog));
}

int run_driver_info(const app::DriverInfoRequest& request) {
    auto catalog = detail::load_driver_catalog(request.config_path);
    if (!catalog.has_value()) {
        return cli::present_error(catalog.error().message);
    }
    return cli::present_driver_info(request.name, app::describe_driver(*catalog, request.name));
}

int run_interface_list(const app::InterfaceListRequest&) {
    const ipsource::SystemNetworkInterfaces interfaces;
    return cli::present_interface_list(app::list_interfaces(interfaces));
}

int run_interface_ip(const app::InterfaceIpRequest& request) {
    const ipsource::SystemNetworkInterfaces interfaces;
    return cli::present_interface_ip(request.name, app::interface_addresses(interfaces, request.name));
}

int run_info(const app::InfoRequest&) {
    return cli::present_info();
}

}  // namespace composition::detail
