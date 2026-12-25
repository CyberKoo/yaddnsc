//
// net — reusable candidate-address dialing and SNI defaulting helpers.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_DIAL_HPP
#define YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_DIAL_HPP

#include <chrono>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "coro/scope.hpp"
#include "coro/task.hpp"
#include "domain/network/inet_address.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"

namespace net {

/// Result of failing to connect to any candidate address.
struct DialFailure {
    bool empty{false};
    bool timed_out{false};
    IoError error{IoError::CONNECTION_FAILED};
};

/// Default TLS SNI to @p host when it is a hostname (not an IP literal) and
/// @p base.sni_hostname is unset. RFC 6066 §3 forbids IP literals in SNI.
[[nodiscard]] inline TlsOptions resolve_sni(TlsOptions base, const std::string_view host) {
    if (!base.sni_hostname.has_value() && !host.empty() && !domain::InetAddress::parse(host).has_value()) {
        base.sni_hostname = std::string(host);
    }
    return base;
}

/// Dial candidate @p addresses in order using @p make_candidate(address) -> handle
/// (an owning pointer whose pointee implements `ensure_connected()`). Each attempt
/// is bounded by @p connect_timeout when positive; timeouts advance to the next
/// candidate. Returns the first connected handle or the last failure observed.
template<typename MakeCandidate>
[[nodiscard]] auto dial_first(std::span<const domain::InetAddress> addresses,
                              const std::chrono::milliseconds connect_timeout, MakeCandidate make_candidate)
    -> coro::Task<std::expected<decltype(make_candidate(std::declval<const domain::InetAddress&>())), DialFailure>> {
    using Handle = decltype(make_candidate(std::declval<const domain::InetAddress&>()));
    if (addresses.empty()) {
        co_return std::unexpected(DialFailure{.empty = true});
    }

    DialFailure last{};
    for (const domain::InetAddress& address : addresses) {
        Handle candidate = make_candidate(address);
        auto attempt = [&candidate]() -> coro::Task<std::expected<void, IoError>> {
            co_return co_await candidate->ensure_connected();
        };
        if (connect_timeout.count() > 0) {
            auto bounded = co_await coro::with_timeout(connect_timeout, std::move(attempt));
            if (bounded.timed_out) {
                last = DialFailure{.timed_out = true, .error = IoError::CONNECTION_FAILED};
                continue;
            }
            if (*bounded) {
                co_return candidate;
            }
            last = DialFailure{.error = (*bounded).error()};
        } else if (auto connected = co_await attempt(); connected) {
            co_return candidate;
        } else {
            last = DialFailure{.error = connected.error()};
        }
    }
    co_return std::unexpected(last);
}

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_DIAL_HPP
