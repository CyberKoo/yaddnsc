#ifndef YADDNSC_INFRASTRUCTURE_IP_SOURCE_SOURCE_SYSTEM_NETWORK_INTERFACES_H
#define YADDNSC_INFRASTRUCTURE_IP_SOURCE_SOURCE_SYSTEM_NETWORK_INTERFACES_H

#include <optional>
#include <string>
#include <vector>

#include "application/ports/network_interfaces.h"

namespace ipsource {

/// SystemNetworkInterfaces — app::NetworkInterfacesPort adapter over the OS
/// interface enumeration helpers (`iface_util`).
///
/// Stateless and thread-safe: each call reads a live getifaddrs() snapshot.
/// Failure: throws std::system_error if the underlying OS enumeration fails.
class SystemNetworkInterfaces final : public app::NetworkInterfacesPort {
public:
    [[nodiscard]] std::vector<std::string> names() const override;

    /// std::nullopt when the interface does not exist.
    [[nodiscard]] std::optional<std::vector<domain::InetAddress>> addresses(const std::string& name) const override;

    /// One getifaddrs() pass for the whole listing.
    [[nodiscard]] std::vector<app::InterfaceInfo> list() const override;
};

}  // namespace ipsource

#endif  // YADDNSC_INFRASTRUCTURE_IP_SOURCE_SOURCE_SYSTEM_NETWORK_INTERFACES_H
