//
// app — one coroutine update cycle (implementation).
//

#include "update_task.h"

#include <chrono>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "application/log_macros.h"
#include "application/ports/driver_update.h"
#include "application/ports/ip_source.h"
#include "application/ports/resolver.h"
#include "application/services.h"
#include "coro/scope.hpp"
#include "domain/config/runtime_config.h"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error.h"
#include "domain/error/dns_error_info.h"
#include "domain/error/error.h"
#include "domain/network/address_policy.h"
#include "domain/network/inet_address.h"
#include "domain/update/driver_update_command.h"
#include "domain/update/update_decision.h"
#include "domain/update/update_task.h"
#include "support/fmt.hpp"

namespace app {

coro::Task<UpdateCycleOutcome> update_task(const domain::UpdateTask& task, const Services& services) {
    const auto& subdomain = task.subdomain;
    const std::string_view rd_type = domain::record_kind_to_str(subdomain.type);

    // --- Step 1: local IP -------------------------------------------------
    // The source gets its own budget so a stalled provider (a peer that
    // accepts and never answers) fails this cycle in seconds instead of
    // holding it to the cycle budget — the coroutine HTTP layer has no I/O
    // timeout, so the bound is composed here like the DNS read below.

    IpSourceQuery query{
        .record_kind = subdomain.type,
        .source_kind = subdomain.ip_source,
        .interface = subdomain.interface,
        .param = subdomain.ip_source_param,
    };
    auto source_result =
        co_await coro::with_timeout(services.policy.ip_source_budget, services.ip_source.resolve(std::move(query)));
    if (source_result.timed_out) {
        // Our own budget fired: a transient source
        // failure, not an abort — skip this cycle.
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(services.policy.ip_source_budget).count();
        YLOG_WARN(services.logger,
                  "Failed to resolve the local IP address for \"{}\" ({}); skipping update: IP source timed out after "
                  "{}s",
                  task.fqdn, rd_type, seconds);
        co_return std::unexpected(domain::UpdateError{domain::UpdateError::Code::SKIPPED_NO_ADDRESS,
                                                      fmt::format("IP source timed out after {}s", seconds)});
    }

    auto& candidates = *source_result;
    if (!candidates) {
        YLOG_WARN(services.logger, "Failed to resolve the local IP address for \"{}\" ({}); skipping update: {}",
                  task.fqdn, rd_type, candidates.error().message);
        co_return std::unexpected(
            domain::UpdateError{domain::UpdateError::Code::SKIPPED_NO_ADDRESS, std::move(candidates.error().message)});
    }

    const auto local_ip = domain::select_address(*candidates, subdomain.type, subdomain.address_policy);
    if (!local_ip) {
        YLOG_WARN(services.logger, "No valid IP address found for \"{}\" ({}); skipping update", task.fqdn, rd_type);
        co_return std::unexpected(
            domain::UpdateError{domain::UpdateError::Code::SKIPPED_NO_ADDRESS, "No valid IP address found"});
    }

    // --- Step 2: current DNS records (unless force_update) ----------------
    // A failed lookup never blocks the update: it is mapped to an empty
    // record list, which decides the same as a successful empty answer.

    std::vector<std::string> records;
    if (!task.force_update) {
        // The read gets its own budget so a resolver that never answers
        // surfaces in seconds instead of holding the whole cycle to
        // cycle budget. Timeout is a scope property composed here, not an
        // I/O parameter — the new exchange layer has none.
        auto read = co_await coro::with_timeout(services.policy.dns_read_budget,
                                                services.resolver.resolve(task.fqdn, subdomain.type));

        if (read.timed_out) {
            // Our own budget fired: a transient read failure, not an abort —
            // proceed with the update on an empty record list.
            YLOG_WARN(services.logger, R"(DNS lookup for "{}" ({}) timed out after {}s; proceeding with update)",
                      task.fqdn, rd_type,
                      std::chrono::duration_cast<std::chrono::seconds>(services.policy.dns_read_budget).count());
        } else {
            auto& resolved = *read;
            if (!resolved) {
                // Cannot verify the current record (transient failure, NXDOMAIN,
                // NODATA, ...) — proceed with the update anyway: pushing an
                // unchanged record is harmless, while skipping a changed one is not.
                YLOG_WARN(services.logger, R"(DNS lookup for "{}" ({}) failed ({}), proceeding with update: {})",
                          task.fqdn, rd_type, domain::error_to_str(resolved.error().code), resolved.error().message);
            } else {
                records = std::move(*resolved);
            }
        }
    }

    // --- Step 3: decision (only an entirely matching RRset means unchanged) ---

    const auto local_addr = local_ip->to_string();
    const auto decision = domain::decide_update(records, local_addr, task.force_update);
    switch (decision) {
        case domain::UpdateDecision::SKIP_NO_ADDRESS:
            // Unreachable: step 1 already returned. Kept for exhaustive
            // switching over the decision contract.
            co_return std::unexpected(
                domain::UpdateError{domain::UpdateError::Code::SKIPPED_NO_ADDRESS, "No valid IP address found"});
        case domain::UpdateDecision::SKIP_UNCHANGED:
            YLOG_DEBUG(services.logger, "Domain \"{}\" ({}) unchanged ({}), skipping update", task.fqdn, rd_type,
                       local_addr);
            co_return UpdateCycleResult{decision};
        case domain::UpdateDecision::UPDATE_CHANGED:
            if (!records.empty()) {
                YLOG_DEBUG(services.logger, "Domain \"{}\" ({}) will be updated to {} (was {})", task.fqdn, rd_type,
                           local_addr, fmt::join(records, ", "));
            } else {
                YLOG_DEBUG(services.logger, "Domain \"{}\" ({}) will be updated to {} (no current record)", task.fqdn,
                           rd_type, local_addr);
            }
            break;
        case domain::UpdateDecision::UPDATE_FORCED:
            YLOG_DEBUG(services.logger, "Force update triggered for \"{}\" ({})", task.fqdn, rd_type);
            break;
    }

    // --- Step 4: delegate to the driver update port -----------------------

    domain::DriverUpdateCommand command{
        .driver_params = subdomain.driver_params,
        .ip_address = *local_ip,
        .record_kind = subdomain.type,
        .domain = task.domain.name,
        .subdomain = subdomain.name,
        .fqdn = task.fqdn,
    };

    auto result = co_await services.gateway.update(task.domain.driver, std::move(command));
    if (!result) {
        switch (result.error().code) {
            case domain::DriverError::Code::NOT_FOUND:
                YLOG_ERROR(services.logger, "Skipping the update for \"{}\" ({}): {}", task.fqdn, rd_type,
                           result.error().message);
                break;
            case domain::DriverError::Code::UNKNOWN:
                // Exception escaped the driver (e.g. parameter parse failure) —
                // the log wording is kept stable for compatibility.
                YLOG_ERROR(services.logger, "Unhandled exception during update of \"{}\": {}", task.fqdn,
                           result.error().message);
                break;
            default:
                // The driver already logged the upstream/HTTP failure itself.
                YLOG_DEBUG(services.logger, "Driver update for \"{}\" ({}) failed: {}", task.fqdn, rd_type,
                           result.error().message);
                break;
        }
        const auto retry_after = result.error().retry_after;
        co_return std::unexpected(domain::UpdateError{domain::UpdateError::Code::DRIVER_FAILED,
                                                      std::move(result.error().message), retry_after});
    }

    if (decision == domain::UpdateDecision::UPDATE_FORCED) {
        YLOG_INFO(services.logger, "Domain \"{}\" ({}) force-updated to {}", task.fqdn, rd_type, local_addr);
    } else {
        YLOG_INFO(services.logger, "Domain \"{}\" ({}) updated to {}", task.fqdn, rd_type, local_addr);
    }
    co_return UpdateCycleResult{decision};
}

}  // namespace app
