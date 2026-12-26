#ifndef YADDNSC_COMPOSITION_SHARED_POLICY_H
#define YADDNSC_COMPOSITION_SHARED_POLICY_H

#include <chrono>

#include "application/services.h"
#include "infrastructure/dns/endpoint/policy.h"

#include "min_update_interval.h"

namespace composition::detail {

/// Production defaults shared by the command assembly paths.
inline constexpr dns::Policy DNS_POLICY{};
/// Per-record budget for one driver's configuration validation. Injected, not
/// defaulted downstream, so daemon and `config test` apply the same deadline to
/// the same plugin call.
inline constexpr std::chrono::milliseconds CONFIG_VALIDATION_BUDGET{5000};
inline constexpr std::chrono::milliseconds STARTUP_JITTER_BUDGET{5000};
inline constexpr std::chrono::seconds DNS_DIAGNOSTIC_BUDGET{30};
inline constexpr app::UpdatePolicy UPDATE_POLICY{
    .driver_validation_budget = CONFIG_VALIDATION_BUDGET,
    .max_startup_jitter = STARTUP_JITTER_BUDGET,
    .min_update_interval = std::chrono::seconds{YADDNSC_MIN_UPDATE_INTERVAL},
};

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_POLICY_H
