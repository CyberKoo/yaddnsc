#include "abi_result.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>

#include <yaddnsc/sdk/driver_abi.h>
#include <yaddnsc/util/format.hpp>  // IWYU pragma: keep

#include "support/fmt.hpp"

namespace plugin::detail {

bool has_valid_plugin_error(const yaddnsc_error& error, yaddnsc_status returned_status) noexcept {
    return yaddnsc_status_is_valid(returned_status) && error.struct_size >= YADDNSC_ERROR_MIN_SIZE &&
           yaddnsc_status_is_valid(error.status) && error.status == returned_status &&
           yaddnsc_string_is_valid(error.message);
}

domain::DriverError map_error(yaddnsc_status status, std::string_view plugin_message, std::string_view driver_name,
                              std::string_view fqdn, std::uint32_t retry_after_seconds) {
    using Code = domain::DriverError::Code;
    std::string message = !plugin_message.empty() ? std::string(plugin_message)
                                                  : fmt::format("Driver '{}' update failed for {}", driver_name, fqdn);
    const std::chrono::seconds retry{retry_after_seconds};
    Code code = Code::UNKNOWN;
    switch (status) {
        case YADDNSC_STATUS_RATE_LIMITED:
            code = Code::RATE_LIMITED;
            break;
        case YADDNSC_STATUS_INVALID_CONFIG:
        case YADDNSC_STATUS_INTERNAL_ERROR:
            code = Code::UNKNOWN;
            break;
        case YADDNSC_STATUS_NETWORK_ERROR:
        case YADDNSC_STATUS_AUTHENTICATION_FAILED:
        case YADDNSC_STATUS_UPSTREAM_REJECTED:
        case YADDNSC_STATUS_UNSUPPORTED_RECORD:
        case YADDNSC_STATUS_INVALID_RESPONSE:
            code = Code::UPDATE_FAILED;
            break;
        default:
            // INVALID_ARGUMENT and unknown codes indicate a contract bug.
            code = Code::UNKNOWN;
            break;
    }
    return {code, std::move(message), retry};
}

domain::DriverError invalid_plugin_result(std::string_view driver_name, std::string_view entry) {
    return {domain::DriverError::Code::UNKNOWN,
            fmt::format("Driver '{}' returned an invalid {} ABI error report", driver_name, entry),
            std::chrono::seconds{0}};
}

domain::DriverError map_validate_error(yaddnsc_status, std::string_view plugin_message, std::string_view driver_name) {
    std::string message = !plugin_message.empty()
                              ? std::string(plugin_message)
                              : fmt::format("Driver '{}' rejected its driver_params configuration", driver_name);
    return {domain::DriverError::Code::UNKNOWN, std::move(message), std::chrono::seconds{0}};
}

}  // namespace plugin::detail
