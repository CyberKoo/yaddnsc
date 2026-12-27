#ifndef YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_POLICY_H
#define YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_POLICY_H

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace dns {

/// DNS scheduling, strategy, and stage budgets, copied from composition into
/// backends. Durations configure local cancel scopes; no absolute deadline is
/// forwarded. Session admission belongs to the caller's scope, outside an
/// attempt budget.
struct Policy {
    std::chrono::milliseconds attempt_budget{3000};
    std::chrono::milliseconds connect_budget{2000};
    std::chrono::milliseconds wire_budget{1000};
    std::chrono::milliseconds family_collection_window{50};
    std::chrono::milliseconds retry_backoff{50};
    std::uint32_t max_retries{1};
    /// Cap on recovery rounds when multiple backends are configured.
    /// Effective multi-backend recovery rounds = min(max_retries, max_recovery_rounds).
    std::uint32_t max_recovery_rounds{1};
    std::size_t max_concurrent{3};
    /// Whether negative answers (NXDOMAIN / NODATA) permit querying remaining
    /// backends (true protects against stale/split-horizon caches; false
    /// short-circuits on the first negative answer).
    bool failover_on_negative{true};
    /// Passive health cooldown applied to a backend after a retryable failure
    /// (0ms disables health demotion). Demoted backends are ordered last rather
    /// than dropped, so lookups still proceed if every backend is cooling down.
    std::chrono::milliseconds failure_cooldown{0};
};

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_POLICY_H
