#include "services.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <exception>
#include <string_view>
#include <utility>

#include <yaddnsc/sdk/driver_abi.h>

#include "infrastructure/logging/external_logger.h"
#include "infrastructure/plugin/detail/host_services.h"

namespace plugin {

namespace {

using detail::write_error;

}  // namespace

HostAsyncServicesContext::HostAsyncServicesContext(const logging::ExternalLogger& logger,
                                                   const std::atomic<bool>& cancelled)
    : logger_(logger), cancelled_(cancelled) {
    services_ = yaddnsc_async_services{
        .struct_size = static_cast<uint32_t>(sizeof(yaddnsc_async_services)),
        .abi_major = YADDNSC_DRIVER_ABI_MAJOR,
        .abi_minor = YADDNSC_DRIVER_ABI_MINOR,
        .context = this,
        .log = &log_entry,
        .is_cancelled = &is_cancelled_entry,
        .http_start = &http_start_entry,
        .http_cancel = &http_cancel_entry,
        .log_enabled = &log_enabled_entry,
    };
}

void HostAsyncServicesContext::mark_delivered(const uint64_t op_id) noexcept {
    std::erase(active_ops_, op_id);
}

std::int32_t HostAsyncServicesContext::is_cancelled() const noexcept {
    return cancelled_.load(std::memory_order_acquire) ? 1 : 0;
}

void HostAsyncServicesContext::log(yaddnsc_log_level level, yaddnsc_string message,
                                   const yaddnsc_source_location* location) {
    detail::log_record(logger_, level, message, location);
}

std::int32_t HostAsyncServicesContext::log_enabled(yaddnsc_log_level level) const noexcept {
    return detail::query_log_enabled(logger_, level);
}

yaddnsc_status HostAsyncServicesContext::http_start(const yaddnsc_http_request& request, uint64_t* out_op_id,
                                                    yaddnsc_error* out_error) {
    if (out_op_id == nullptr) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, "out_op_id must not be null");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    *out_op_id = 0;
    if (commands_ == nullptr) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, "async HTTP command sink is not available");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    if (phase_ != Phase::BEGIN && phase_ != Phase::RESUME) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT,
                    "http_start is only available during async begin/resume");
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

    AsyncStartCommand command;
    try {
        auto [url, copied] = detail::copy_http_request(request, *method);
        command.url = std::move(url);
        command.request = std::move(copied);
    } catch (...) {
        record_defect(std::current_exception());
        write_error(out_error, YADDNSC_STATUS_INTERNAL_ERROR, "async HTTP request copy failed");
        return YADDNSC_STATUS_INTERNAL_ERROR;
    }

    if (next_op_id_ == 0) {
        write_error(out_error, YADDNSC_STATUS_INTERNAL_ERROR, "async op id space exhausted");
        return YADDNSC_STATUS_INTERNAL_ERROR;
    }
    command.op_id = next_op_id_++;
    bool op_tracked = false;
    try {
        active_ops_.push_back(command.op_id);
        op_tracked = true;
        *out_op_id = command.op_id;
        commands_->starts.push_back(std::move(command));
    } catch (...) {
        record_defect(std::current_exception());
        if (op_tracked) {
            active_ops_.pop_back();
        }
        *out_op_id = 0;
        write_error(out_error, YADDNSC_STATUS_INTERNAL_ERROR, "async HTTP command copy failed");
        return YADDNSC_STATUS_INTERNAL_ERROR;
    }
    return YADDNSC_STATUS_OK;
}

yaddnsc_status HostAsyncServicesContext::http_cancel(uint64_t op_id, yaddnsc_error* out_error) {
    if (commands_ == nullptr) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, "async HTTP command sink is not available");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    if (phase_ != Phase::BEGIN && phase_ != Phase::RESUME) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT,
                    "http_cancel is only available during async begin/resume");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    if (op_id == 0 || std::ranges::find(active_ops_, op_id) == active_ops_.end()) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, "unknown or already-delivered async op");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    if (std::ranges::find(commands_->cancels, op_id) == commands_->cancels.end()) {
        try {
            commands_->cancels.push_back(op_id);
        } catch (...) {
            record_defect(std::current_exception());
            write_error(out_error, YADDNSC_STATUS_INTERNAL_ERROR, "async HTTP cancel copy failed");
            return YADDNSC_STATUS_INTERNAL_ERROR;
        }
    }
    return YADDNSC_STATUS_OK;
}

void HostAsyncServicesContext::log_entry(void* context, yaddnsc_log_level level, yaddnsc_string message,
                                         const yaddnsc_source_location* location) noexcept {
    if (context == nullptr) {
        return;
    }
    try {
        static_cast<HostAsyncServicesContext*>(context)->log(level, message, location);
    } catch (...) {
    }
}

std::int32_t HostAsyncServicesContext::log_enabled_entry(void* context, yaddnsc_log_level level) noexcept {
    if (context == nullptr) {
        return 0;
    }
    return static_cast<HostAsyncServicesContext*>(context)->log_enabled(level);
}

std::int32_t HostAsyncServicesContext::is_cancelled_entry(void* context) noexcept {
    return context == nullptr ? 0 : static_cast<HostAsyncServicesContext*>(context)->is_cancelled();
}

yaddnsc_status HostAsyncServicesContext::http_start_entry(void* context, const yaddnsc_http_request* request,
                                                          uint64_t* out_op_id, yaddnsc_error* out_error) noexcept {
    if (out_op_id != nullptr) {
        *out_op_id = 0;
    }
    if (context == nullptr || request == nullptr) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, "context and request must not be null");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    try {
        return static_cast<HostAsyncServicesContext*>(context)->http_start(*request, out_op_id, out_error);
    } catch (...) {
        static_cast<HostAsyncServicesContext*>(context)->record_defect(std::current_exception());
        write_error(out_error, YADDNSC_STATUS_INTERNAL_ERROR, "unknown exception during async http_start");
        return YADDNSC_STATUS_INTERNAL_ERROR;
    }
}

yaddnsc_status HostAsyncServicesContext::http_cancel_entry(void* context, uint64_t op_id,
                                                           yaddnsc_error* out_error) noexcept {
    if (context == nullptr) {
        write_error(out_error, YADDNSC_STATUS_INVALID_ARGUMENT, "context must not be null");
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    try {
        return static_cast<HostAsyncServicesContext*>(context)->http_cancel(op_id, out_error);
    } catch (...) {
        static_cast<HostAsyncServicesContext*>(context)->record_defect(std::current_exception());
        write_error(out_error, YADDNSC_STATUS_INTERNAL_ERROR, "unknown exception during async http_cancel");
        return YADDNSC_STATUS_INTERNAL_ERROR;
    }
}

}  // namespace plugin
