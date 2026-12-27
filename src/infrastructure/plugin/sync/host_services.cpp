//
// plugin — the per-call Host Services table over the coroutine bridge
// (implementation).
//

#include "host_services.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <yaddnsc/sdk/driver_abi.h>

#include "coro/cancelled.h"
#include "infrastructure/http/types.h"
#include "infrastructure/logging/external_logger.h"
#include "infrastructure/plugin/detail/abi_string.h"
#include "infrastructure/plugin/detail/entry_error.hpp"
#include "infrastructure/plugin/detail/host_services.h"
#include "infrastructure/plugin/sync/bridge.h"

namespace plugin {

namespace {

using detail::write_error;

}  // namespace

HostServicesContext::HostServicesContext(Bridge& bridge, const logging::ExternalLogger& logger,
                                         std::shared_ptr<BridgeSession> session)
    : HostServicesContext(&bridge, logger, std::move(session)) {}

HostServicesContext::HostServicesContext(Bridge* bridge, const logging::ExternalLogger& logger,
                                         std::shared_ptr<BridgeSession> session)
    : bridge_(bridge), logger_(logger), session_(std::move(session)) {}

std::string_view HostServicesContext::arena_copy(std::string_view value) {
    return string_arena_.emplace_back(value);
}

std::string_view HostServicesContext::arena_store(std::string value) {
    return string_arena_.emplace_back(std::move(value));
}

void HostServicesContext::log(yaddnsc_log_level level, yaddnsc_string message,
                              const yaddnsc_source_location* location) {
    detail::log_record(logger_, level, message, location);
}

void HostServicesContext::log_entry(void* context, yaddnsc_log_level level, yaddnsc_string message,
                                    const yaddnsc_source_location* location) noexcept {
    if (context == nullptr) {
        return;
    }
    // Contract: logging failure must never fail an update — and a host
    // exception (e.g. bad_alloc) must never escape into the plugin's
    // C frame.
    try {
        static_cast<HostServicesContext*>(context)->log(level, message, location);
    } catch (...) {
    }
}

std::int32_t HostServicesContext::log_enabled_entry(void* context, yaddnsc_log_level level) noexcept {
    if (context == nullptr) {
        return 0;
    }
    return detail::query_log_enabled(static_cast<HostServicesContext*>(context)->logger_, level);
}

yaddnsc_status HostServicesContext::http_exchange_entry(void* context, const yaddnsc_http_request* request,
                                                        yaddnsc_http_response* out_response,
                                                        yaddnsc_error* out_error) noexcept {
    if (context == nullptr || request == nullptr || out_response == nullptr) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, "context, request and out_response must not be null");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    if (request->struct_size < YADDNSC_HTTP_REQUEST_MIN_SIZE) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, "http request struct_size too small");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    if (out_response->struct_size < YADDNSC_HTTP_RESPONSE_MIN_SIZE) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, "http response struct_size too small");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    if (static_cast<HostServicesContext*>(context)->phase_ != Phase::UPDATE) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT,
                    "http_exchange is only available during yaddnsc_driver_update");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    // A host exception (including bad_alloc while copying into the arena)
    // must never escape into the plugin's C frame. Its reporting path uses a
    // fixed buffer, so handling allocation failure does not allocate again.
    try {
        return static_cast<HostServicesContext*>(context)->http_exchange(*request, out_response, out_error);
    } catch (const coro::Cancelled&) {
        write_error(out_error, YADDNSC_STATUS_CANCELLED, "the request was cancelled");
        return YADDNSC_STATUS_CANCELLED;
    } catch (const std::exception& e) {
        static_cast<HostServicesContext*>(context)->record_defect(std::current_exception());
        write_error(out_error, YADDNSC_STATUS_INTERNAL_ERROR,
                    detail::copy_thread_local_error(e.what(), "host exception during HTTP exchange"));
    } catch (...) {
        static_cast<HostServicesContext*>(context)->record_defect(std::current_exception());
        write_error(out_error, YADDNSC_STATUS_INTERNAL_ERROR, "unknown host exception during http exchange");
    }
    return YADDNSC_STATUS_INTERNAL_ERROR;
}

yaddnsc_status HostServicesContext::http_exchange(const yaddnsc_http_request& request,
                                                  yaddnsc_http_response* out_response, yaddnsc_error* out_error) {
    if (bridge_ == nullptr) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT,
                    "http_exchange is only available during yaddnsc_driver_update");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    const auto method = detail::validate_http_request(request);
    if (!method.has_value()) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, method.error());
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    if (is_cancelled() != 0) {
        write_error(out_error, YADDNSC_STATUS_CANCELLED, "the request was cancelled");
        return YADDNSC_STATUS_CANCELLED;
    }

    // Build the request the bridge will carry to the loop, then block the
    // worker on the loop-side answer.
    auto [url, copied] = detail::copy_http_request(request, *method);
    auto call = std::make_shared<BridgeCall>(std::move(url), std::move(copied), session_);
    auto response = bridge_->exchange(std::move(call));

    if (!response) {
        auto& error = response.error();
        if (error.defect) {
            record_defect(std::move(error.defect));
        }
        // The bridge translates cancellation, transport failures and defects
        // into the existing ABI status vocabulary before fulfilling the promise.
        const yaddnsc_status status = error.code;
        if (out_error != nullptr && out_error->struct_size >= YADDNSC_ERROR_MIN_SIZE) {
            const auto retry_after = error.retry_after_seconds;
            write_error(out_error, status, arena_store(std::move(error.message)), retry_after);
        }
        return status;
    }

    // Fill the caller-provided response struct; every view points into this
    // context's arena and stays valid until the cycle returns.
    const auto& stored = response_arena_.emplace_back(std::move(*response));
    out_response->status_code = static_cast<uint32_t>(stored.status());
    const auto body = stored.bytes();
    out_response->body = yaddnsc_bytes{body.data(), body.size()};

    auto& header_array = header_array_arena_.emplace_back();
    header_array.reserve(stored.headers().size());
    for (const auto& [name, value] : stored.headers()) {
        header_array.push_back({yaddnsc_string{name.data(), name.size()}, yaddnsc_string{value.data(), value.size()}});
    }
    out_response->headers = header_array.data();
    out_response->header_count = header_array.size();
    out_response->struct_size =
        std::min(out_response->struct_size, static_cast<uint32_t>(sizeof(yaddnsc_http_response)));
    return YADDNSC_STATUS_OK;
}

}  // namespace plugin
