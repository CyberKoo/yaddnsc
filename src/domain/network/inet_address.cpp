#include "inet_address.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

#include "support/ip_literal.h"

namespace domain {

// ===========================================================================
// Inet4Address
// ===========================================================================

std::optional<Inet4Address> Inet4Address::parse(const std::string_view addr) noexcept {
    const auto parsed = support::ip_literal::parse_ipv4(addr);
    if (!parsed) {
        return std::nullopt;
    }
    return from_bytes(*parsed);
}

Inet4Address Inet4Address::from_bytes(const AddrType& bytes) noexcept {
    Inet4Address result;
    result.addr_ = bytes;
    return result;
}

Inet4Address Inet4Address::from_array(const AddrType& addr) noexcept {
    return from_bytes(addr);
}

std::string Inet4Address::to_string() const {
    return support::ip_literal::format_ipv4(addr_);
}

// ===========================================================================
// Inet6Address
// ===========================================================================

std::optional<Inet6Address> Inet6Address::parse(const std::string_view addr) noexcept {
    if (addr.empty()) {
        return std::nullopt;
    }

    // Extract the numeric scope ID if present ("fe80::1%2"). Only a numeric id
    // is accepted: an interface name ("%eth0") cannot be resolved here, and
    // dropping it would leave a link-local address without its zone.
    std::string_view literal = addr;
    std::uint32_t scope_id = 0;
    if (const auto pct = addr.find('%'); pct != std::string_view::npos) {
        literal = addr.substr(0, pct);
        const std::string_view scope_str = addr.substr(pct + 1);
        if (scope_str.empty()) {
            return std::nullopt;
        }
        std::uint32_t val = 0;
        const auto [ptr, ec] = std::from_chars(scope_str.data(), scope_str.data() + scope_str.size(), val);
        if (ec != std::errc{} || ptr != scope_str.data() + scope_str.size()) {
            return std::nullopt;
        }
        scope_id = val;
    }

    const auto parsed = support::ip_literal::parse_ipv6(literal);
    if (!parsed) {
        return std::nullopt;
    }
    return from_bytes(*parsed, scope_id);
}

Inet6Address Inet6Address::from_bytes(const AddrType& bytes, const std::uint32_t scope_id) noexcept {
    Inet6Address result;
    result.addr_ = bytes;
    result.scope_id_ = scope_id;
    return result;
}

Inet6Address Inet6Address::from_array(const AddrType& addr, const std::uint32_t scope_id) noexcept {
    return from_bytes(addr, scope_id);
}

std::string Inet6Address::to_string() const {
    return support::ip_literal::format_ipv6(addr_);
}

// ===========================================================================
// InetAddress (variant wrapper)
// ===========================================================================

std::optional<InetAddress> InetAddress::parse(const std::string_view addr) noexcept {
    if (addr.empty()) {
        return std::nullopt;
    }

    // Try IPv4 first (cheaper).
    if (auto v4 = Inet4Address::parse(addr)) {
        return InetAddress{*v4};
    }

    // Then try IPv6.
    if (auto v6 = Inet6Address::parse(addr)) {
        return InetAddress{*v6};
    }

    return std::nullopt;
}

std::optional<InetAddress> InetAddress::from_bytes(const std::span<const std::uint8_t> bytes) noexcept {
    switch (bytes.size()) {
        case 4: {
            Inet4Address::AddrType arr{};
            std::ranges::copy(bytes, arr.begin());
            return InetAddress{Inet4Address::from_bytes(arr)};
        }
        case 16: {
            Inet6Address::AddrType arr{};
            std::ranges::copy(bytes, arr.begin());
            return InetAddress{Inet6Address::from_bytes(arr)};
        }
        default:
            return std::nullopt;
    }
}

AddressFamily InetAddress::get_family() const noexcept {
    return std::visit([](const auto& a) noexcept { return a.get_family(); }, addr_);
}

std::string InetAddress::to_string() const {
    return std::visit([](const auto& a) { return a.to_string(); }, addr_);
}

std::array<std::uint8_t, 16> InetAddress::get_address() const noexcept {
    std::array<std::uint8_t, 16> result{};
    std::visit([&result](const auto& a) noexcept { std::ranges::copy(a.addr(), result.begin()); }, addr_);
    return result;
}

bool InetAddress::is_loopback() const noexcept {
    return std::visit([](const auto& a) noexcept { return a.is_loopback(); }, addr_);
}

bool InetAddress::is_multicast() const noexcept {
    return std::visit([](const auto& a) noexcept { return a.is_multicast(); }, addr_);
}

bool InetAddress::is_unspecified() const noexcept {
    return std::visit([](const auto& a) noexcept { return a.is_unspecified(); }, addr_);
}

bool InetAddress::is_link_local() const noexcept {
    const auto* v6 = as_v6();
    return v6 != nullptr && v6->is_link_local();
}

bool InetAddress::is_site_local() const noexcept {
    const auto* v6 = as_v6();
    return v6 != nullptr && v6->is_site_local();
}

bool InetAddress::is_ula() const noexcept {
    const auto* v6 = as_v6();
    return v6 != nullptr && v6->is_ula();
}

std::uint32_t InetAddress::get_scope_id() const noexcept {
    const auto* v6 = as_v6();
    return v6 != nullptr ? v6->get_scope_id() : 0;
}

}  // namespace domain
