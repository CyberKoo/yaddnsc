#include "iface_util.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <expected>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "domain/network/address_family.h"
#include "domain/network/address_policy.h"
#include "domain/network/inet_address.h"
#include "infrastructure/ip_source/system/ipv6_flags.h"

namespace {
using CandidateMap = std::map<std::string, std::vector<domain::AddressCandidate>, std::less<>>;

/// RAII deleter for the getifaddrs() linked list.
using IfAddrPtr = std::unique_ptr<ifaddrs, decltype(&freeifaddrs)>;

[[nodiscard]] std::expected<IfAddrPtr, std::error_code> query_ifaddrs() {
    ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) == -1) {
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return IfAddrPtr{ifa, &freeifaddrs};
}

/// Enumerate interfaces that carry IPv4/IPv6 addresses. Kernel IPv6 flag
/// collection (Netlink/ioctl) is opt-in so callers that discard flags never
/// pay for an extra kernel dump.
[[nodiscard]] std::expected<CandidateMap, std::error_code> enumerate_interfaces(
    const bool with_ipv6_flags, const std::optional<std::string_view> filter_interface = std::nullopt) {
    auto ifaddrs = query_ifaddrs();
    if (!ifaddrs) {
        return std::unexpected(ifaddrs.error());
    }

    CandidateMap result;
    std::optional<ipsource::Ipv6FlagSnapshot> ipv6_flags;

    for (auto* ifa = ifaddrs->get(); ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || ifa->ifa_name == nullptr) {
            continue;
        }
        if (filter_interface && *filter_interface != ifa->ifa_name) {
            continue;
        }
        const auto family = ifa->ifa_addr->sa_family;
        if (family == AF_INET) {
            const auto* in = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
            domain::Inet4Address::AddrType array{};
            const auto bytes =
                std::span{reinterpret_cast<const std::uint8_t*>(&in->sin_addr.s_addr), domain::Inet4Address::ADDR_LEN};
            std::ranges::copy(bytes, array.begin());
            result[ifa->ifa_name].push_back(
                domain::AddressCandidate{.address = domain::InetAddress{domain::Inet4Address::from_bytes(array)}});
        } else if (family == AF_INET6) {
            const auto* in6 = reinterpret_cast<const sockaddr_in6*>(ifa->ifa_addr);
            domain::Inet6Address::AddrType array{};
            std::ranges::copy(in6->sin6_addr.s6_addr, array.begin());
            const auto address = domain::Inet6Address::from_bytes(array, in6->sin6_scope_id);
            domain::AddressFlags flags{};
            if (with_ipv6_flags) {
                if (!ipv6_flags) {
                    ipv6_flags.emplace();
                }
                flags = ipv6_flags->lookup(ifa->ifa_name, *in6);
            }
            result[ifa->ifa_name].push_back(
                domain::AddressCandidate{.address = domain::InetAddress{address}, .flags = flags});
        }
    }

    return result;
}
}  // anonymous namespace

std::expected<std::vector<std::string>, std::error_code> ipsource::get_interfaces() {
    auto interface_map = enumerate_interfaces(/*with_ipv6_flags=*/false);
    if (!interface_map) {
        return std::unexpected(interface_map.error());
    }
    std::vector<std::string> interfaces;
    interfaces.reserve(interface_map->size());
    std::ranges::transform(*interface_map, std::back_inserter(interfaces), [](const auto& kv) { return kv.first; });
    return interfaces;
}

std::expected<std::optional<std::vector<domain::InetAddress>>, std::error_code> ipsource::get_addresses(
    const std::string_view interface_name) {
    auto all = enumerate_interfaces(/*with_ipv6_flags=*/false, interface_name);
    if (!all) {
        return std::unexpected(all.error());
    }
    if (const auto it = all->find(interface_name); it != all->end()) {
        std::vector<domain::InetAddress> addresses;
        addresses.reserve(it->second.size());
        for (const auto& candidate : it->second) {
            addresses.push_back(candidate.address);
        }
        return std::optional<std::vector<domain::InetAddress>>{std::move(addresses)};
    }
    return std::optional<std::vector<domain::InetAddress>>{std::nullopt};
}

std::expected<std::optional<std::vector<domain::AddressCandidate>>, std::error_code> ipsource::get_address_candidates(
    const std::string_view interface_name) {
    auto all = enumerate_interfaces(/*with_ipv6_flags=*/true, interface_name);
    if (!all) {
        return std::unexpected(all.error());
    }
    if (const auto it = all->find(interface_name); it != all->end()) {
        return std::optional<std::vector<domain::AddressCandidate>>{std::move(it->second)};
    }
    return std::optional<std::vector<domain::AddressCandidate>>{std::nullopt};
}

std::expected<std::vector<ipsource::InterfaceAddresses>, std::error_code> ipsource::get_all() {
    auto interface_map = enumerate_interfaces(/*with_ipv6_flags=*/false);
    if (!interface_map) {
        return std::unexpected(interface_map.error());
    }
    std::vector<InterfaceAddresses> all;
    all.reserve(interface_map->size());
    for (auto& [name, candidates] : *interface_map) {
        std::vector<domain::InetAddress> addresses;
        addresses.reserve(candidates.size());
        for (const auto& candidate : candidates) {
            addresses.push_back(candidate.address);
        }
        all.push_back(InterfaceAddresses{.name = name, .addresses = std::move(addresses)});
    }
    return all;
}

std::expected<std::optional<unsigned int>, std::error_code> ipsource::get_default_interface_index(
    const domain::AddressFamily family) {
    const auto native = family == domain::AddressFamily::IPV6 ? AF_INET6 : AF_INET;
    auto ifaddrs = query_ifaddrs();
    if (!ifaddrs) {
        return std::unexpected(ifaddrs.error());
    }
    for (auto* ifa = ifaddrs->get(); ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || static_cast<int>(ifa->ifa_addr->sa_family) != native) {
            continue;
        }
        if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0 ||
            (ifa->ifa_flags & IFF_POINTOPOINT) != 0) {
            continue;
        }
        if (const unsigned int index = ::if_nametoindex(ifa->ifa_name); index > 0) {
            return std::optional<unsigned int>{index};
        }
    }
    return std::optional<unsigned int>{std::nullopt};
}

std::optional<unsigned int> ipsource::interface_index(const std::string_view name) {
    if (name.empty() || name.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string owned{name};
    const unsigned int index = ::if_nametoindex(owned.c_str());
    return index > 0 ? std::optional<unsigned int>{index} : std::nullopt;
}

std::optional<std::string> ipsource::interface_name(const unsigned int index) {
    if (index == 0) {
        return std::nullopt;
    }
    std::array<char, IF_NAMESIZE> buf{};
    if (::if_indextoname(index, buf.data()) == nullptr) {
        return std::nullopt;
    }
    return std::string{buf.data()};
}
