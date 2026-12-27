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
namespace {

/// Step 1: resolve candidate addresses within the IP-source budget and pick the
/// preferred local address according to the subdomain's address policy.
[[nodiscard]] coro::Task<std::expected<domain::InetAddress, domain::UpdateError>> resolve_local_address(
    const domain::UpdateTask& task, const Services& services, const std::string_view rd_type) {
    const auto& subdomain = task.subdomain;
    IpSourceQuery query{
        .record_kind = subdomain.type,
        .source_kind = subdomain.ip_source,
        .interface = subdomain.interface,
        .param = subdomain.ip_source_param,
    };
    auto source_result =
        co_await coro::with_timeout(services.policy.ip_source_budget, services.ip_source.resolve(std::move(query)));
    if (source_result.timed_out) {
        // Our own budget fired: a transient source failure, not an abort — skip this cycle.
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
    co_return *local_ip;
}

/// Step 2: fetch current DNS records unless force_update is active.
/// A failed or timed-out lookup never blocks the update and falls back to an empty list.
[[nodiscard]] coro::Task<std::vector<std::string>> fetch_current_records(const domain::UpdateTask& task,
                                                                         const Services& services,
                                                                         const std::string_view rd_type) {
    if (task.force_update) {
        co_return {};
    }

    auto read = co_await coro::with_timeout(services.policy.dns_read_budget,
                                            services.resolver.resolve(task.fqdn, task.subdomain.type));
    if (read.timed_out) {
        YLOG_WARN(services.logger, R"(DNS lookup for "{}" ({}) timed out after {}s; proceeding with update)", task.fqdn,
                  rd_type, std::chrono::duration_cast<std::chrono::seconds>(services.policy.dns_read_budget).count());
        co_return {};
    }

    auto& resolved = *read;
    if (!resolved) {
        // Cannot verify the current record (transient failure, NXDOMAIN, NODATA, ...) —
        // proceed with the update anyway: pushing an unchanged record is harmless, while
        // skipping a changed one is not.
        YLOG_WARN(services.logger, R"(DNS lookup for "{}" ({}) failed ({}), proceeding with update: {})", task.fqdn,
                  rd_type, domain::error_to_str(resolved.error().code), resolved.error().message);
        co_return {};
    }
    co_return std::move(*resolved);
}

/// Step 4: invoke the driver gateway to publish the address and log the outcome.
[[nodiscard]] coro::Task<UpdateCycleOutcome> apply_driver_update(
    const domain::UpdateTask& task, const Services& services, const domain::InetAddress& local_ip,
    const std::string_view local_addr, const domain::UpdateDecision decision, const std::string_view rd_type) {
    const auto& subdomain = task.subdomain;
    domain::DriverUpdateCommand command{
        .driver_params = subdomain.driver_params,
        .ip_address = local_ip,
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

}  // namespace

coro::Task<UpdateCycleOutcome> update_task(const domain::UpdateTask& task, const Services& services) {
    const std::string_view rd_type = domain::record_kind_to_str(task.subdomain.type);

    auto local_ip = co_await resolve_local_address(task, services, rd_type);
    if (!local_ip.has_value()) {
        co_return std::unexpected(std::move(local_ip.error()));
    }

    const auto records = co_await fetch_current_records(task, services, rd_type);

    const auto local_addr = local_ip->to_string();
    const auto decision = domain::decide_update(records, local_addr, task.force_update);
    switch (decision) {
        case domain::UpdateDecision::SKIP_NO_ADDRESS:
            // Unreachable: step 1 already returned. Kept for exhaustive switching.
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

    co_return co_await apply_driver_update(task, services, *local_ip, local_addr, decision, rd_type);
}

}  // namespace app
