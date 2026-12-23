//
// ip_source — platform-isolated IPv6 kernel address flag queries.
//

#ifndef YADDNSC_INFRASTRUCTURE_IP_SOURCE_SYSTEM_IPV6_FLAGS_H
#define YADDNSC_INFRASTRUCTURE_IP_SOURCE_SYSTEM_IPV6_FLAGS_H

#include <memory>

#include <netinet/in.h>

#include "domain/network/address_policy.h"

namespace ipsource {

/// One-pass snapshot/session for querying kernel IPv6 address flags
/// (tentative, DAD-failed/duplicated, deprecated, temporary).
///
/// Platform isolation: Linux queries Netlink RTM_GETADDR once at construction;
/// macOS and BSD (FreeBSD, NetBSD, OpenBSD, DragonFly) reuse a single AF_INET6
/// socket for SIOCGIFAFLAG_IN6 ioctl queries. Unsupported platforms and
/// restricted environments degrade cleanly to default AddressFlags{}.
///
/// Thread safety: independent per instance; do not share across threads.
class Ipv6FlagSnapshot {
public:
    Ipv6FlagSnapshot();
    ~Ipv6FlagSnapshot() noexcept;

    Ipv6FlagSnapshot(const Ipv6FlagSnapshot&) = delete;
    Ipv6FlagSnapshot& operator=(const Ipv6FlagSnapshot&) = delete;
    Ipv6FlagSnapshot(Ipv6FlagSnapshot&&) noexcept;
    Ipv6FlagSnapshot& operator=(Ipv6FlagSnapshot&&) noexcept;

    /// Look up kernel address flags for one IPv6 address on `ifname`.
    [[nodiscard]] domain::AddressFlags lookup(const char* ifname, const sockaddr_in6& addr) const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ipsource

#endif  // YADDNSC_INFRASTRUCTURE_IP_SOURCE_SYSTEM_IPV6_FLAGS_H
