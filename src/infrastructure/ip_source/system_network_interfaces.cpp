#include "system_network_interfaces.h"

#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include "domain/network/inet_address.h"
#include "infrastructure/ip_source/system/iface_util.h"

namespace ipsource {

std::vector<std::string> SystemNetworkInterfaces::names() const {
    auto result = get_interfaces();
    if (!result) {
        throw std::system_error(result.error(), "getifaddrs() failed");
    }
    return std::move(*result);
}

std::optional<std::vector<domain::InetAddress>> SystemNetworkInterfaces::addresses(const std::string_view name) const {
    auto result = get_addresses(name);
    if (!result) {
        throw std::system_error(result.error(), "getifaddrs() failed");
    }
    return std::move(*result);
}

std::vector<app::InterfaceInfo> SystemNetworkInterfaces::list() const {
    auto rows = get_all();
    if (!rows) {
        throw std::system_error(rows.error(), "getifaddrs() failed");
    }
    std::vector<app::InterfaceInfo> items;
    items.reserve(rows->size());
    for (auto& row : *rows) {
        items.push_back(app::InterfaceInfo{.name = std::move(row.name), .addresses = std::move(row.addresses)});
    }
    return items;
}

}  // namespace ipsource
