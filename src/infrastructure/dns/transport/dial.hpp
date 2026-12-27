//
// dns — shared endpoint resolution and address-list dialling for encrypted DNS
// resolvers (DoT / DoQ).
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_TRANSPORT_DIAL_HPP
#define YADDNSC_INFRASTRUCTURE_DNS_TRANSPORT_DIAL_HPP

#include <chrono>
#include <coroutine>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "coro/task.hpp"
#include "domain/error/dns_error.h"
#include "domain/error/dns_error_info.h"
#include "domain/network/inet_address.h"
#include "infrastructure/network/address/host_resolver.h"
#include "infrastructure/network/transport/dial.hpp"
#include "infrastructure/network/transport/io_error.h"
#include "support/fmt.hpp"

namespace dns::detail {

/// Map a transport dial failure to a DNS error with a consistent transport label.
[[nodiscard]] inline domain::DnsErrorInfo map_dial_failure(const net::DialFailure failure,
                                                           const std::string_view transport) {
    if (failure.empty) {
        return {domain::DnsError::CONNECTION, fmt::format("No {} address", transport)};
    }
    if (failure.timed_out) {
        return {domain::DnsError::RETRY, fmt::format("{} connection timed out", transport)};
    }
    if (failure.error == net::IoError::TLS_HANDSHAKE_FAILED) {
        return {domain::DnsError::CONNECTION, fmt::format("{} TLS handshake failed", transport)};
    }
    return {domain::DnsError::CONNECTION, fmt::format("{} connection failed", transport)};
}

/// Resolve @p host via @p resolve and dial the first reachable address within
/// @p connect_budget per address.
template<typename MakeConn>
[[nodiscard]] auto dial_endpoint(const net::HostResolver& resolve, std::string host, const std::string_view transport,
                                 const std::chrono::milliseconds connect_budget, MakeConn&& make_conn)
    -> coro::Task<std::expected<std::invoke_result_t<MakeConn&, const domain::InetAddress&>, domain::DnsErrorInfo>> {
    auto resolved = co_await resolve(host, std::nullopt);
    if (!resolved) {
        co_return std::unexpected(domain::DnsErrorInfo{
            domain::DnsError::CONNECTION,
            fmt::format(R"({} endpoint "{}" resolution failed: {})", transport, host, resolved.error().message)});
    }
    auto dialed = co_await net::dial_first(*resolved, connect_budget, std::forward<MakeConn>(make_conn));
    if (!dialed) {
        co_return std::unexpected(map_dial_failure(dialed.error(), transport));
    }
    co_return std::move(*dialed);
}

}  // namespace dns::detail

#endif  // YADDNSC_INFRASTRUCTURE_DNS_TRANSPORT_DIAL_HPP
