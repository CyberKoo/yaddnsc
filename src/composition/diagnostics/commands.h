#ifndef YADDNSC_COMPOSITION_DIAGNOSTICS_COMMANDS_H
#define YADDNSC_COMPOSITION_DIAGNOSTICS_COMMANDS_H

namespace app {
struct DriverInfoRequest;
struct DriverListRequest;
struct InfoRequest;
struct InterfaceIpRequest;
struct InterfaceListRequest;
}  // namespace app

namespace Composition::detail {
[[nodiscard]] int run_driver_list(const app::DriverListRequest& request);
[[nodiscard]] int run_driver_info(const app::DriverInfoRequest& request);
[[nodiscard]] int run_interface_list(const app::InterfaceListRequest& request);
[[nodiscard]] int run_interface_ip(const app::InterfaceIpRequest& request);
[[nodiscard]] int run_info(const app::InfoRequest& request);
}  // namespace Composition::detail

#endif  // YADDNSC_COMPOSITION_DIAGNOSTICS_COMMANDS_H
