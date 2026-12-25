#ifndef YADDNSC_INFRASTRUCTURE_IP_SOURCE_SYSTEM_IFACE_UTIL_H
#define YADDNSC_INFRASTRUCTURE_IP_SOURCE_SYSTEM_IFACE_UTIL_H

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "domain/network/address_policy.h"
#include "domain/network/inet_address.h"

namespace domain {
enum class AddressFamily;
}  // namespace domain

/// InterfaceUtil — low-level utility for enumerating local network interfaces
///                 and their IP addresses.
///
/// Each call reads a live getifaddrs() snapshot. No shared cache, locks or
/// single-flight completion waits. A name may disappear between calls; the
/// one-pass get_all() is the consistent read for listings.
///
/// These synchronous metadata reads may block. Call them before the loop
/// starts, or in an owned coro::offload packet during runtime; never directly
/// on the loop thread. Worker inputs and snapshots must own their storage.
///
/// Failure: OS enumeration failures return std::unexpected(std::error_code)
/// preserving errno rather than throwing raw runtime_error.
///
/// @note Thread-safe: snapshots are owned independently by each caller.
namespace ipsource {

/// One interface's name and addresses from a shared enumeration pass.
struct InterfaceAddresses {
    std::string name;
    std::vector<domain::InetAddress> addresses;
};

/// Get a list of all network interface names that have at least one
/// IPv4 or IPv6 address.
/// @return  Interface names (e.g. "eth0", "lo", "wlan0"), or OS error code.
[[nodiscard]] std::expected<std::vector<std::string>, std::error_code> get_interfaces();

/// Get all IP addresses (v4 and v6) assigned to a given interface.
/// @param interface_name  Name of the network interface.
/// @return                IP addresses assigned to the interface;
///                        std::nullopt when the interface does not exist;
///                        or OS error code when getifaddrs() fails.
[[nodiscard]] std::expected<std::optional<std::vector<domain::InetAddress>>, std::error_code> get_addresses(
    std::string_view interface_name);

/// Get all IP address candidates (with kernel IPv6 address flags when
/// available on the platform) assigned to a given interface.
/// @param interface_name  Name of the network interface.
/// @return                Address candidates assigned to the interface;
///                        std::nullopt when the interface does not exist;
///                        or OS error code when getifaddrs() fails.
[[nodiscard]] std::expected<std::optional<std::vector<domain::AddressCandidate>>, std::error_code>
get_address_candidates(std::string_view interface_name);

/// Every interface with its addresses from a single getifaddrs() pass —
/// the consistent one-pass form of get_interfaces() + get_addresses().
[[nodiscard]] std::expected<std::vector<InterfaceAddresses>, std::error_code> get_all();

/// Get the index of the default interface for a family: the first interface
/// that is UP, neither loopback nor point-to-point, and carries an address of
/// that family. std::nullopt when none qualifies.
[[nodiscard]] std::expected<std::optional<unsigned int>, std::error_code> get_default_interface_index(
    domain::AddressFamily family);

/// Look up the OS interface index for @p interface_name.
/// Returns std::nullopt if the name is empty, contains NUL, or does not exist.
[[nodiscard]] std::optional<unsigned int> interface_index(std::string_view interface_name);

/// Look up the OS interface name for @p index.
/// Returns std::nullopt if no interface has that index.
[[nodiscard]] std::optional<std::string> interface_name(unsigned int index);
}  // namespace ipsource

#endif  // YADDNSC_INFRASTRUCTURE_IP_SOURCE_SYSTEM_IFACE_UTIL_H
