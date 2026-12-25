#ifndef YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_POLICY_H
#define YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_POLICY_H

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "domain/error/dns_error.h"

namespace dns {

/// An incomplete/failed view must not be reported as a definitive negative.
/// Among negative answers, NODATA is stronger evidence of existence than NXDOMAIN.
[[nodiscard]] constexpr int error_priority(const domain::DnsError code) noexcept {
    switch (code) {
        case domain::DnsError::INVALID_QUERY:
            return 6;
        case domain::DnsError::CONFIG:
            return 5;
        case domain::DnsError::PARSE:
            return 4;
        case domain::DnsError::NODATA:
            return 2;
        case domain::DnsError::NX_DOMAIN:
            return 1;
        default:
            return 3;
    }
}

/// DNS scheduling and stage budgets, copied from composition into backends.
/// Durations configure local cancel scopes; no absolute deadline is forwarded.
/// Session admission belongs to the caller's scope, outside an attempt budget.
struct Policy {
    std::chrono::milliseconds attempt_budget{3000};
    std::chrono::milliseconds connect_budget{2000};
    std::chrono::milliseconds wire_budget{1000};
    std::chrono::milliseconds family_collection_window{50};
    std::chrono::milliseconds retry_backoff{50};
    std::uint32_t max_retries{1};
    std::size_t max_concurrent{3};
};

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_POLICY_H
