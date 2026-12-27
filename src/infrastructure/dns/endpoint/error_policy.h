//
// dns — error classification, precedence, and multi-backend error aggregation
// shared by Dispatcher and Bootstrap.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_ERROR_POLICY_H
#define YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_ERROR_POLICY_H

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "domain/error/dns_error.h"
#include "domain/error/dns_error_info.h"
#include "support/fmt.hpp"

namespace dns {

/// Precedence used when aggregating outcomes from multiple servers/families.
///
/// An incomplete or failed view must not be masked by a definitive negative
/// answer from another upstream. Among negative answers, NODATA is stronger
/// evidence of name existence than NXDOMAIN.
///
/// Deliberately exhaustive (no `default:`): adding a new `DnsError` forces an
/// explicit precedence placement at compile time.
[[nodiscard]] constexpr int error_priority(const domain::DnsError code) noexcept {
    switch (code) {
        case domain::DnsError::INVALID_QUERY:
            return 6;
        case domain::DnsError::CONFIG:
            return 5;
        case domain::DnsError::PARSE:
            return 4;
        case domain::DnsError::CONNECTION:
        case domain::DnsError::RETRY:
        case domain::DnsError::SERVER_REFUSED:
        case domain::DnsError::UNKNOWN:
            return 3;
        case domain::DnsError::NODATA:
            return 2;
        case domain::DnsError::NX_DOMAIN:
            return 1;
    }
    std::unreachable();
}

/// True only for INVALID_QUERY, the single error that stops a search for this
/// name immediately: every other code describes the answering backend.
[[nodiscard]] constexpr bool is_definitive(const domain::DnsError code) noexcept {
    return code == domain::DnsError::INVALID_QUERY;
}

/// True for authoritative negative answers (NXDOMAIN or NOERROR/NODATA).
[[nodiscard]] constexpr bool is_negative_answer(const domain::DnsError code) noexcept {
    return code == domain::DnsError::NX_DOMAIN || code == domain::DnsError::NODATA;
}

/// True when retrying the same query against the same backend may succeed.
[[nodiscard]] constexpr bool is_retryable(const domain::DnsError code) noexcept {
    return code == domain::DnsError::RETRY || code == domain::DnsError::CONNECTION;
}

/// Slot-indexed error aggregator shared by Dispatcher and Bootstrap.
///
/// Indexed by `[0, slot_count)` so recovery rounds supersede a backend's earlier
/// transient failure in O(1) without heap-allocated tree nodes.
class ErrorAccumulator {
public:
    explicit ErrorAccumulator(const std::size_t slot_count) : slots_(slot_count) {}

    /// Record or replace the latest error reported by @p slot.
    void record(const std::size_t slot, domain::DnsErrorInfo error) {
        if (slot >= slots_.size()) {
            slots_.resize(slot + 1);
        }
        slots_[slot] = std::move(error);
    }

    [[nodiscard]] bool empty() const noexcept {
        return std::ranges::none_of(slots_, [](const auto& slot) noexcept { return slot.has_value(); });
    }

    /// Return the highest-priority diagnosis recorded across all slots.
    /// When @p append_negative_summary is true and a higher-priority failure
    /// outranks negative answers, appends `; negative responses: NXDOMAIN=X, NODATA=Y`.
    [[nodiscard]] domain::DnsErrorInfo best(const std::string_view host,
                                            const bool append_negative_summary = true) const {
        const domain::DnsErrorInfo* chosen = nullptr;
        std::size_t nxdomains = 0;
        std::size_t nodata = 0;
        for (const auto& entry : slots_) {
            if (!entry.has_value()) {
                continue;
            }
            const auto& error = *entry;
            nxdomains += error.code == domain::DnsError::NX_DOMAIN ? 1U : 0U;
            nodata += error.code == domain::DnsError::NODATA ? 1U : 0U;
            if (chosen == nullptr || error_priority(error.code) > error_priority(chosen->code)) {
                chosen = &error;
            }
        }
        if (chosen == nullptr) {
            return {domain::DnsError::UNKNOWN, fmt::format(R"(No resolver reported a diagnosis for "{}")", host)};
        }
        auto result = *chosen;
        if (append_negative_summary && ((nxdomains != 0 && result.code != domain::DnsError::NX_DOMAIN) ||
                                        (nodata != 0 && result.code != domain::DnsError::NODATA))) {
            result.message += fmt::format("; negative responses: NXDOMAIN={}, NODATA={}", nxdomains, nodata);
        }
        return result;
    }

private:
    std::vector<std::optional<domain::DnsErrorInfo>> slots_;
};

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_ENDPOINT_ERROR_POLICY_H
