#include "commands.h"

#include "application/diagnostics.h"
#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/shared/assembly.h"
#include "infrastructure/ip_source/source/system_network_interfaces.h"
#include "infrastructure/plugin/driver_catalog.h"

namespace Composition::detail {

int run_driver_list(const app::DriverListRequest& request) {
    const auto catalog = internal::load_driver_catalog(request.config_path);
    return Cli::present_driver_list(app::list_drivers(catalog));
}

int run_driver_info(const app::DriverInfoRequest& request) {
    const auto catalog = internal::load_driver_catalog(request.config_path);
    return Cli::present_driver_info(request.name, catalog.describe(request.name));
}

int run_interface_list(const app::InterfaceListRequest&) {
    const ipsource::SystemNetworkInterfaces interfaces;
    return Cli::present_interface_list(app::list_interfaces(interfaces));
}

int run_interface_ip(const app::InterfaceIpRequest& request) {
    const ipsource::SystemNetworkInterfaces interfaces;
    return Cli::present_interface_ip(request.name, interfaces.addresses(request.name));
}

int run_info(const app::InfoRequest&) {
    return Cli::present_info();
}

}  // namespace Composition::detail
