//
// ip_source — platform-isolated IPv6 kernel address flag queries
// (implementation).
//

#include "ipv6_flags.h"

#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "config_cmake.h"
#if YADDNSC_HAVE_LINUX_NETLINK
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#elif YADDNSC_HAVE_BSD_IN6_FLAGS
#include <netinet6/in6_var.h>
#include <sys/ioctl.h>
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <utility>

#include "domain/network/address_policy.h"
#include "domain/network/inet_address.h"
#include "support/platform/fd.hpp"

namespace ipsource {

#if YADDNSC_HAVE_LINUX_NETLINK

namespace {

using FlagsKey = std::pair<unsigned int, domain::Inet6Address::AddrType>;
using FlagsMap = std::map<FlagsKey, domain::AddressFlags>;

[[nodiscard]] domain::AddressFlags decode_linux_ifa_flags(const std::uint32_t raw_flags) noexcept {
    domain::AddressFlags parsed{};
    parsed.tentative = (raw_flags & IFA_F_TENTATIVE) != 0;
    parsed.dad_failed = (raw_flags & IFA_F_DADFAILED) != 0;
    parsed.deprecated = (raw_flags & IFA_F_DEPRECATED) != 0;
    parsed.temporary = (raw_flags & IFA_F_TEMPORARY) != 0;
    return parsed;
}

void parse_netlink_addr_attrs(const std::span<const std::uint8_t> attrs, const unsigned int if_index,
                              std::uint32_t raw_flags, FlagsMap& out) {
    domain::Inet6Address::AddrType addr_bytes{};
    bool has_local = false;
    bool has_addr = false;

    std::size_t attr_offset = 0;
    while (attr_offset + sizeof(rtattr) <= attrs.size()) {
        rtattr attr{};
        std::memcpy(&attr, attrs.data() + attr_offset, sizeof(attr));
        if (attr.rta_len < sizeof(rtattr) || attr_offset + attr.rta_len > attrs.size()) {
            break;
        }
        const std::size_t payload_offset = attr_offset + RTA_LENGTH(0);
        const std::size_t payload_len = attr.rta_len - RTA_LENGTH(0);
        if (attr.rta_type == IFA_FLAGS && payload_len >= sizeof(std::uint32_t)) {
            std::memcpy(&raw_flags, attrs.data() + payload_offset, sizeof(raw_flags));
        } else if (attr.rta_type == IFA_LOCAL && payload_len == addr_bytes.size()) {
            std::memcpy(addr_bytes.data(), attrs.data() + payload_offset, addr_bytes.size());
            has_local = true;
            has_addr = true;
        } else if (attr.rta_type == IFA_ADDRESS && !has_local && payload_len == addr_bytes.size()) {
            std::memcpy(addr_bytes.data(), attrs.data() + payload_offset, addr_bytes.size());
            has_addr = true;
        }
        attr_offset += RTA_ALIGN(attr.rta_len);
    }

    if (has_addr) {
        out[{if_index, addr_bytes}] = decode_linux_ifa_flags(raw_flags);
    }
}

/// Parse one Netlink datagram chunk into `out`. Returns true when NLMSG_DONE,
/// NLMSG_ERROR, or framing truncation terminates the dump.
[[nodiscard]] bool parse_netlink_chunk(const std::span<const std::uint8_t> chunk, FlagsMap& out) {
    std::size_t offset = 0;
    while (offset + sizeof(nlmsghdr) <= chunk.size()) {
        nlmsghdr hdr{};
        std::memcpy(&hdr, chunk.data() + offset, sizeof(hdr));
        if (hdr.nlmsg_len < sizeof(nlmsghdr) || offset + hdr.nlmsg_len > chunk.size()) {
            return true;
        }
        if (hdr.nlmsg_type == NLMSG_DONE || hdr.nlmsg_type == NLMSG_ERROR) {
            return true;
        }
        if (hdr.nlmsg_type == RTM_NEWADDR && hdr.nlmsg_len >= NLMSG_LENGTH(sizeof(ifaddrmsg))) {
            ifaddrmsg msg{};
            std::memcpy(&msg, chunk.data() + offset + NLMSG_HDRLEN, sizeof(msg));
            if (msg.ifa_family == AF_INET6) {
                const std::size_t attrs_start = offset + NLMSG_HDRLEN + NLMSG_ALIGN(sizeof(ifaddrmsg));
                const std::size_t msg_end = offset + hdr.nlmsg_len;
                if (attrs_start <= msg_end) {
                    parse_netlink_addr_attrs(chunk.subspan(attrs_start, msg_end - attrs_start),
                                             static_cast<unsigned int>(msg.ifa_index), msg.ifa_flags, out);
                }
            }
        }
        offset += NLMSG_ALIGN(hdr.nlmsg_len);
    }
    return false;
}

}  // namespace

struct Ipv6FlagSnapshot::Impl {
    FlagsMap flags_map;
    mutable std::map<std::string, unsigned int, std::less<>> ifindex_cache;

    Impl() {
        support::UniqueFd sock(::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE));
        if (!sock) {
            return;
        }

        struct NetlinkRequest {
            nlmsghdr header;
            ifaddrmsg message;
        };

        NetlinkRequest req{};
        req.header.nlmsg_len = NLMSG_LENGTH(sizeof(ifaddrmsg));
        req.header.nlmsg_type = RTM_GETADDR;
        req.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
        req.header.nlmsg_seq = 1;
        req.message.ifa_family = AF_INET6;

        if (::send(sock.get(), &req, req.header.nlmsg_len, 0) < 0) {
            return;
        }

        std::array<std::uint8_t, 16384> buffer{};
        for (;;) {
            const ssize_t received = ::recv(sock.get(), buffer.data(), buffer.size(), 0);
            if (received <= 0) {
                break;
            }
            if (parse_netlink_chunk(std::span{buffer.data(), static_cast<std::size_t>(received)}, flags_map)) {
                break;
            }
        }
    }

    [[nodiscard]] domain::AddressFlags lookup(const char* ifname, const sockaddr_in6& addr) const noexcept {
        if (ifname == nullptr) {
            return {};
        }
        unsigned int ifindex = 0;
        const std::string_view name_view{ifname};
        if (const auto cached = ifindex_cache.find(name_view); cached != ifindex_cache.end()) {
            ifindex = cached->second;
        } else {
            ifindex = ::if_nametoindex(ifname);
            try {
                ifindex_cache.emplace(std::string(name_view), ifindex);
            } catch (...) {
            }
        }
        if (ifindex == 0) {
            return {};
        }
        domain::Inet6Address::AddrType addr_bytes{};
        std::ranges::copy(addr.sin6_addr.s6_addr, addr_bytes.begin());
        if (const auto it = flags_map.find({ifindex, addr_bytes}); it != flags_map.end()) {
            return it->second;
        }
        return {};
    }
};

#elif YADDNSC_HAVE_BSD_IN6_FLAGS

struct Ipv6FlagSnapshot::Impl {
    support::UniqueFd sock;

    Impl() noexcept
#ifdef SOCK_CLOEXEC
        : sock(::socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0))
#else
        : sock(::socket(AF_INET6, SOCK_DGRAM, 0))
#endif
    {
    }

    [[nodiscard]] domain::AddressFlags lookup(const char* ifname, const sockaddr_in6& addr) const noexcept {
        domain::AddressFlags parsed{};
        if (!sock || ifname == nullptr) {
            return parsed;
        }
#if defined(SIOCGIFAFLAG_IN6)
        in6_ifreq ifr6{};
        std::strncpy(ifr6.ifr_name, ifname, IFNAMSIZ - 1);
        ifr6.ifr_name[IFNAMSIZ - 1] = '\0';
        ifr6.ifr_addr = addr;
        if (::ioctl(sock.get(), SIOCGIFAFLAG_IN6, &ifr6) == 0) {
            const auto raw_flags = ifr6.ifr_ifru.ifru_flags6;
#if defined(IN6_IFF_TENTATIVE)
            parsed.tentative = (raw_flags & IN6_IFF_TENTATIVE) != 0;
#endif
#if defined(IN6_IFF_DUPLICATED)
            parsed.dad_failed = (raw_flags & IN6_IFF_DUPLICATED) != 0;
#endif
#if defined(IN6_IFF_DEPRECATED)
            parsed.deprecated = (raw_flags & IN6_IFF_DEPRECATED) != 0;
#endif
#if defined(IN6_IFF_TEMPORARY)
            parsed.temporary = (raw_flags & IN6_IFF_TEMPORARY) != 0;
#endif
        }
#else
        static_cast<void>(addr);
#endif
        return parsed;
    }
};

#else

struct Ipv6FlagSnapshot::Impl {
    [[nodiscard]] domain::AddressFlags lookup(const char*, const sockaddr_in6&) const noexcept { return {}; }
};

#endif

Ipv6FlagSnapshot::Ipv6FlagSnapshot() : impl_(std::make_unique<Impl>()) {}

Ipv6FlagSnapshot::~Ipv6FlagSnapshot() noexcept = default;

Ipv6FlagSnapshot::Ipv6FlagSnapshot(Ipv6FlagSnapshot&&) noexcept = default;

Ipv6FlagSnapshot& Ipv6FlagSnapshot::operator=(Ipv6FlagSnapshot&&) noexcept = default;

domain::AddressFlags Ipv6FlagSnapshot::lookup(const char* ifname, const sockaddr_in6& addr) const noexcept {
    return impl_ != nullptr ? impl_->lookup(ifname, addr) : domain::AddressFlags{};
}

}  // namespace ipsource
