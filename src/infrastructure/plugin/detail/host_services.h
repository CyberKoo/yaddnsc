#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_HOST_SERVICES_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_HOST_SERVICES_H

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <yaddnsc/sdk/driver_abi.h>

#include "application/ports/log_level.h"
#include "domain/update/driver_update_command.h"
#include "infrastructure/http/types.h"
#include "infrastructure/logging/external_logger.h"

namespace plugin::detail {

/// Map ABI values without throwing. Unknown levels use INFO; unknown methods
/// are rejected rather than silently selecting a verb.
[[nodiscard]] app::LogLevel to_log_level(yaddnsc_log_level level) noexcept;
[[nodiscard]] std::optional<http::Method> to_http_method(yaddnsc_http_method method) noexcept;

/// Validate all borrowed views and fields inside an ABI HTTP request prefix.
/// Returns the mapped HTTP method or a static diagnostic string on failure.
[[nodiscard]] std::expected<http::Method, std::string_view> validate_http_request(
    const yaddnsc_http_request& request) noexcept;

/// Copy all borrowed fields of a validated ABI HTTP request into owned storage.
[[nodiscard]] std::pair<std::string, http::Request> copy_http_request(const yaddnsc_http_request& request,
                                                                      http::Method method);

/// Build the borrowed ABI update request struct from an update command plus
/// caller-owned formatted IP string and record-kind string.
[[nodiscard]] yaddnsc_update_request make_update_request(const domain::DriverUpdateCommand& command,
                                                         std::string_view ip_address,
                                                         std::string_view record_kind) noexcept;

/// Write only within the caller's known error prefix, without allocating.
/// Message storage is borrowed: it stays valid until the next ABI entry or
/// service callback on this thread, context destruction, or module unload.
void write_error(yaddnsc_error* out_error, yaddnsc_status status, std::string_view message,
                 uint32_t retry_after_seconds = 0) noexcept;

/// Forward a borrowed log record. The owning C callback contains exceptions;
/// malformed source locations are tolerated and disabled levels do no work.
void log_record(const logging::ExternalLogger& logger, yaddnsc_log_level level, yaddnsc_string message,
                const yaddnsc_source_location* location);

/// Best-effort ABI 1.1 log-level query: 0 disables, 1 allows (and falls back
/// to 1 on any exception so a broken query never drops a log record).
[[nodiscard]] std::int32_t query_log_enabled(const logging::ExternalLogger& logger, yaddnsc_log_level level) noexcept;

}  // namespace plugin::detail

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_HOST_SERVICES_H
