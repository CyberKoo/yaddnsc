//
// dns — shared single-reconnect repair skeleton for persistent encrypted DNS
// transports (DoT and DoQ).
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_PERSISTENT_EXCHANGE_HPP
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_PERSISTENT_EXCHANGE_HPP

#include <coroutine>
#include <cstdint>
#include <expected>
#include <utility>
#include <vector>

#include "coro/task.hpp"
#include "domain/error/dns_error_info.h"

namespace dns::detail {

/// How a persistent transport reacts to a failed exchange.
enum class SessionFailureAction {
    KEEP,             ///< Isolate failure to this query; keep the shared connection alive.
    DROP,             ///< Drop the connection and report the error without repairing.
    DROP_AND_REPAIR,  ///< Drop the connection; if it was reused, reconnect and retry once.
};

/// Result error from a single persistent-session exchange.
struct SessionExchangeError {
    domain::DnsErrorInfo error;
    SessionFailureAction action{SessionFailureAction::KEEP};
};

/// Execute one DNS exchange against a persistent transport, repairing a lost
/// reused connection at most once within the caller's attempt budget.
///
/// Requirements on callbacks:
/// - `acquire()` -> `Task<expected<Session, DnsErrorInfo>>`, where `Session`
///   exposes a boolean member `reused`.
/// - `exchange(Session&)` -> `Task<expected<vector<uint8_t>, SessionExchangeError>>`.
/// - `drop(const Session&)` -> `void` (noexcept teardown of the session).
template<typename AcquireFn, typename ExchangeFn, typename DropFn>
[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> exchange_with_single_repair(
    AcquireFn&& acquire, ExchangeFn&& exchange, DropFn&& drop) {
    auto session = co_await acquire();
    if (!session) {
        co_return std::unexpected(std::move(session.error()));
    }

    auto response = co_await exchange(*session);
    if (response) {
        co_return std::move(*response);
    }

    const SessionFailureAction action = response.error().action;
    const bool repair = session->reused && action == SessionFailureAction::DROP_AND_REPAIR;
    if (action != SessionFailureAction::KEEP) {
        drop(*session);
    }
    if (!repair) {
        co_return std::unexpected(std::move(response.error().error));
    }

    auto retry_session = co_await acquire();
    if (!retry_session) {
        co_return std::unexpected(std::move(retry_session.error()));
    }
    auto retry_response = co_await exchange(*retry_session);
    if (!retry_response) {
        if (retry_response.error().action != SessionFailureAction::KEEP) {
            drop(*retry_session);
        }
        co_return std::unexpected(std::move(retry_response.error().error));
    }
    co_return std::move(*retry_response);
}

}  // namespace dns::detail

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_PERSISTENT_EXCHANGE_HPP
