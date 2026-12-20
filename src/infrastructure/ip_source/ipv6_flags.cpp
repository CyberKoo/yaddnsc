//
// ip_source — platform-isolated IPv6 kernel address flag queries
// (implementation).
//

#include "ipv6_flags.h"

#include <sys/types.h>

#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#if defined(__linux__)
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || \
    defined(__DragonFly__)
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
#include <utility>

#include "domain/address_policy.h"
#include "domain/network/inet_address.h"
#include "support/util/fd.hpp"

namespace ipsource {

#if defined(__linux__)

struct Ipv6FlagSnapshot::Impl {
    using Key = std::pair<unsigned int, domain::Inet6Address::AddrType>;
    std::map<Key, domain::AddressFlags> flags_map;

    Impl() {
        Utils::UniqueFd sock(::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE));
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
            const auto total = static_cast<std::size_t>(received);
            std::size_t offset = 0;
            bool done = false;
            while (offset + sizeof(nlmsghdr) <= total) {
                nlmsghdr hdr{};
                std::memcpy(&hdr, buffer.data() + offset, sizeof(hdr));
                if (hdr.nlmsg_len < sizeof(nlmsghdr) || offset + hdr.nlmsg_len > total) {
                    done = true;
                    break;
                }
                if (hdr.nlmsg_type == NLMSG_DONE || hdr.nlmsg_type == NLMSG_ERROR) {
                    done = true;
                    break;
                }
                if (hdr.nlmsg_type == RTM_NEWADDR && hdr.nlmsg_len >= NLMSG_LENGTH(sizeof(ifaddrmsg))) {
                    ifaddrmsg msg{};
                    std::memcpy(&msg, buffer.data() + offset + NLMSG_HDRLEN, sizeof(msg));
                    if (msg.ifa_family == AF_INET6) {
                        std::uint32_t raw_flags = msg.ifa_flags;
                        domain::Inet6Address::AddrType addr_bytes{};
                        bool has_local = false;
                        bool has_addr = false;

                        std::size_t attr_offset = offset + NLMSG_HDRLEN + NLMSG_ALIGN(sizeof(ifaddrmsg));
                        const std::size_t msg_end = offset + hdr.nlmsg_len;
                        while (attr_offset + sizeof(rtattr) <= msg_end) {
                            rtattr attr{};
                            std::memcpy(&attr, buffer.data() + attr_offset, sizeof(attr));
                            if (attr.rta_len < sizeof(rtattr) || attr_offset + attr.rta_len > msg_end) {
                                break;
                            }
                            const std::size_t payload_offset = attr_offset + RTA_LENGTH(0);
                            const std::size_t payload_len = attr.rta_len - RTA_LENGTH(0);
                            if (attr.rta_type == IFA_FLAGS && payload_len >= sizeof(std::uint32_t)) {
                                std::memcpy(&raw_flags, buffer.data() + payload_offset, sizeof(raw_flags));
                            } else if (attr.rta_type == IFA_LOCAL && payload_len == addr_bytes.size()) {
                                std::memcpy(addr_bytes.data(), buffer.data() + payload_offset, addr_bytes.size());
                                has_local = true;
                                has_addr = true;
                            } else if (attr.rta_type == IFA_ADDRESS && !has_local && payload_len == addr_bytes.size()) {
                                std::memcpy(addr_bytes.data(), buffer.data() + payload_offset, addr_bytes.size());
                                has_addr = true;
                            }
                            attr_offset += RTA_ALIGN(attr.rta_len);
                        }

                        if (has_addr) {
                            domain::AddressFlags parsed{};
                            parsed.tentative = (raw_flags & IFA_F_TENTATIVE) != 0;
                            parsed.dad_failed = (raw_flags & IFA_F_DADFAILED) != 0;
                            parsed.deprecated = (raw_flags & IFA_F_DEPRECATED) != 0;
                            parsed.temporary = (raw_flags & IFA_F_TEMPORARY) != 0;
                            flags_map[{static_cast<unsigned int>(msg.ifa_index), addr_bytes}] = parsed;
                        }
                    }
                }
                offset += NLMSG_ALIGN(hdr.nlmsg_len);
            }
            if (done) {
                break;
            }
        }
    }

    [[nodiscard]] domain::AddressFlags lookup(const char* ifname, const sockaddr_in6& addr) const noexcept {
        if (ifname == nullptr) {
            return {};
        }
        const unsigned int ifindex = ::if_nametoindex(ifname);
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

#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || \
    defined(__DragonFly__)

struct Ipv6FlagSnapshot::Impl {
    Utils::UniqueFd sock;

    Impl() noexcept : sock(::socket(AF_INET6, SOCK_DGRAM, 0)) {}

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
