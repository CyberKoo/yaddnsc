//
// app — the cohesive bundles the coroutine update stack draws on.
//

#ifndef YADDNSC_APPLICATION_SERVICES_H
#define YADDNSC_APPLICATION_SERVICES_H

#include <chrono>

#include "application/ports/driver_update.h"
#include "application/ports/gateway_factory.h"
#include "application/ports/ip_source.h"
#include "application/ports/log.h"
#include "application/ports/resolver.h"
#include "application/ports/stop_signal.h"

namespace app {

/// Stage budgets and pacing policies assembled by composition; cancellation
/// scopes enforce the budgets and scheduling tasks read the pacing limits.
struct UpdatePolicy {
    std::chrono::milliseconds update_budget{30000};
    std::chrono::milliseconds dns_read_budget{4000};
    std::chrono::milliseconds ip_source_budget{10000};
    /// Per-record deadline for the pre-start configuration validation sweep.
    std::chrono::milliseconds driver_validation_budget{5000};
    /// Upper bound on random per-subdomain startup jitter (0 disables jitter).
    /// Clamped per subdomain to half of its update interval.
    std::chrono::milliseconds max_startup_jitter{0};
    /// Upper bound on exponential backoff for consecutive upstream failures
    /// when the provider does not supply a Retry-After hint.
    std::chrono::seconds max_failure_backoff{3600};
    /// Fallback pacing interval (seconds) when an unvalidated configuration
    /// carries a non-positive update interval.
    int min_update_interval{60};
    /// Upper bound on provider-supplied Retry-After delays.
    std::chrono::seconds max_retry_after{3600};
};

/// Services — what one update cycle needs. All references are non-owning and
/// must outlive the run.
struct Services {
    ResolverPort& resolver;
    IpSourcePort& ip_source;
    /// The publishing half of the driver port: one update cycle never
    /// validates a driver's parameters.
    DriverUpdatePort& gateway;
    const LoggerPort& logger;
    UpdatePolicy policy{};
};

/// RuntimeServices — what the main loop needs.
///
/// The driver gateway starts bridge coroutines in the root nursery. Its factory
/// is called once inside the run; runner-owned resources keep the gateway alive
/// until every bridge coroutine has retired.
struct RuntimeServices {
    ResolverPort& resolver;
    IpSourcePort& ip_source;
    const LoggerPort& logger;
    GatewayFactoryPort& gateway_factory;
    StopSignalPort& stop_signal;
    UpdatePolicy policy{};
};

}  // namespace app

#endif  // YADDNSC_APPLICATION_SERVICES_H
