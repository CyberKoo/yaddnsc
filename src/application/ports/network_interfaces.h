#ifndef YADDNSC_APPLICATION_PORTS_NETWORK_INTERFACES_H
#define YADDNSC_APPLICATION_PORTS_NETWORK_INTERFACES_H

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "domain/network/inet_address.h"

namespace app {

/// One interface row: its name and assigned addresses.
struct InterfaceInfo {
    std::string name;
    std::vector<domain::InetAddress> addresses;
};

/// NetworkInterfacesPort — application port for querying the host's network
/// interfaces (names and assigned addresses).
///
/// Used by the environment validator (does a configured interface exist?)
/// and by the `interface list` / `interface ip` diagnostic commands; neither
/// is allowed to call getifaddrs() directly from the application layer.
///
/// Error contract: a missing interface is a routine outcome, reported as
/// std::nullopt from addresses() — never an exception. The
/// "Interface <name> not found" wording is a compatibility contract,
/// preserved verbatim by the CLI presenter and by InterfaceIpSource.
/// names() and list() never fail.
class NetworkInterfacesPort {
public:
    virtual ~NetworkInterfacesPort() = default;

    NetworkInterfacesPort(const NetworkInterfacesPort&) = delete;
    NetworkInterfacesPort& operator=(const NetworkInterfacesPort&) = delete;

    /// Names of all interfaces that carry at least one IPv4/IPv6 address.
    [[nodiscard]] virtual std::vector<std::string> names() const = 0;

    /// All addresses (v4 and v6) assigned to `name`; std::nullopt when the
    /// interface does not exist.
    [[nodiscard]] virtual std::optional<std::vector<domain::InetAddress>> addresses(std::string_view name) const = 0;

    /// Every interface with its addresses from a single enumeration pass —
    /// the consistent read for listings (a name cannot vanish mid-row).
    [[nodiscard]] virtual std::vector<InterfaceInfo> list() const = 0;

protected:
    NetworkInterfacesPort() = default;
    NetworkInterfacesPort(NetworkInterfacesPort&&) noexcept = default;
    NetworkInterfacesPort& operator=(NetworkInterfacesPort&&) noexcept = default;
};

}  // namespace app

#endif  // YADDNSC_APPLICATION_PORTS_NETWORK_INTERFACES_H
