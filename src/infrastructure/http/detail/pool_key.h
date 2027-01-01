//
// http — connection pool isolation key.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOL_KEY_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOL_KEY_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "domain/network/address_family.h"
#include "infrastructure/http/protocol/types.h"

namespace net {
class TlsContext;
}  // namespace net

namespace http {
class H2Runtime;
}  // namespace http

namespace http::detail {

/// Everything that makes two connections non-interchangeable.
///
/// Each pooled entry retains a `std::shared_ptr<const net::TlsContext>`, so the
/// raw context identity stored here cannot be recycled while the entry lives in
/// the pool. Including `version` and `alpn_proto` keeps future protocol policies
/// (such as HTTP/2 ALPN negotiation) strictly isolated from HTTP/1.x entries.
/// `HostResolver` and `StreamFactory` are intentionally excluded: callers
/// sharing one pool assume equivalent resolution and transport policies per
/// origin (use separate pools for split-horizon DNS or distinct factories).
struct PoolKey {
    std::string scheme;
    std::string host;
    std::uint16_t port{0};
    std::optional<std::string> bind_interface{};
    std::optional<domain::AddressFamily> address_family{};
    std::optional<std::string> sni_hostname{};
    const net::TlsContext* tls_context{nullptr};
    const H2Runtime* h2_runtime{nullptr};
    HttpVersion version{HttpVersion::AUTO};
    std::vector<unsigned char> alpn_proto{};

    [[nodiscard]] bool operator==(const PoolKey&) const noexcept = default;
};

struct PoolKeyHash {
    [[nodiscard]] std::size_t operator()(const PoolKey& key) const noexcept {
        std::size_t seed = 0;
        const auto combine = [&seed](const std::size_t value) noexcept {
            seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6U) + (seed >> 2U);
        };
        combine(std::hash<std::string>{}(key.scheme));
        combine(std::hash<std::string>{}(key.host));
        combine(std::hash<std::uint16_t>{}(key.port));
        combine(key.bind_interface ? std::hash<std::string>{}(*key.bind_interface) : std::size_t{0});
        combine(key.address_family ? std::hash<int>{}(static_cast<int>(std::to_underlying(*key.address_family)) + 1)
                                   : std::size_t{0});
        combine(key.sni_hostname ? std::hash<std::string>{}(*key.sni_hostname) : std::size_t{0});
        combine(std::hash<const net::TlsContext*>{}(key.tls_context));
        combine(std::hash<const H2Runtime*>{}(key.h2_runtime));
        combine(std::hash<int>{}(std::to_underlying(key.version)));
        for (const unsigned char byte : key.alpn_proto) {
            combine(static_cast<std::size_t>(byte));
        }
        return seed;
    }
};

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOL_KEY_H
