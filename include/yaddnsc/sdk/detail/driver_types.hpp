#ifndef YADDNSC_SDK_DETAIL_DRIVER_TYPES_HPP
#define YADDNSC_SDK_DETAIL_DRIVER_TYPES_HPP

/// Synchronous C++ driver types (`Services`, `UpdateContext`, `Driver`).
///
/// Separated from `<yaddnsc/sdk/detail/driver_instance.hpp>` so the public
/// `<yaddnsc/sdk/driver.hpp>` umbrella and the host-side ABI instance header
/// form a strictly acyclic include graph.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <yaddnsc/sdk/driver_abi.h>
#include <yaddnsc/sdk/driver_common.hpp>
#include <yaddnsc/sdk/log.hpp>
#include <yaddnsc/sdk/run_update.hpp>

namespace yaddnsc::sdk {

/// Copyable borrowed handle; the host table lives from create through destroy.
class Services {
public:
    using LogEnabledFn = detail::LogEnabledFn;

    explicit Services(const yaddnsc_host_services* services) noexcept : services_(services) {}

    Services(const yaddnsc_host_services* services, LogEnabledFn log_enabled) noexcept
        : services_(services), log_enabled_(log_enabled) {}

    [[nodiscard]] const yaddnsc_host_services* get() const noexcept { return services_; }

    [[nodiscard]] LogEnabledFn log_enabled_fn() const noexcept { return log_enabled_; }

    [[nodiscard]] bool is_cancelled() const noexcept {
        return services_ != nullptr && services_->is_cancelled != nullptr &&
               services_->is_cancelled(services_->context) != 0;
    }

    [[nodiscard]] ExchangeResult exchange(const HttpRequest& request) const {
        if (services_ == nullptr || services_->struct_size < YADDNSC_ABI_VERSION_PREFIX_SIZE ||
            !yaddnsc_abi_provides(services_->abi_major, services_->abi_minor, YADDNSC_DRIVER_ABI_MAJOR, 0) ||
            services_->struct_size < YADDNSC_HOST_SERVICES_MIN_SIZE || services_->context == nullptr ||
            services_->http_exchange == nullptr) {
            return std::unexpected(HttpError{YADDNSC_STATUS_INTERNAL_ERROR, "invalid host services table", 0});
        }
        std::vector<yaddnsc_http_header> c_headers;
        c_headers.reserve(request.headers.size());
        for (const auto& [name, value] : request.headers)
            c_headers.push_back({detail::make_view(name), detail::make_view(value)});
        yaddnsc_http_request c_request{};
        c_request.struct_size = static_cast<uint32_t>(sizeof(c_request));
        c_request.url = detail::make_view(request.url);
        c_request.method = static_cast<yaddnsc_http_method>(request.method);
        c_request.headers = c_headers.empty() ? nullptr : c_headers.data();
        c_request.header_count = c_headers.size();
        c_request.content_type = detail::make_view(request.content_type);
        if (request.body)
            c_request.body = detail::make_bytes(*request.body);
        yaddnsc_http_response c_response{};
        c_response.struct_size = static_cast<uint32_t>(sizeof(c_response));
        yaddnsc_error c_error{};
        c_error.struct_size = static_cast<uint32_t>(sizeof(c_error));
        const auto status = services_->http_exchange(services_->context, &c_request, &c_response, &c_error);
        if (!yaddnsc_status_is_valid(status))
            return std::unexpected(HttpError{YADDNSC_STATUS_INTERNAL_ERROR, "host returned an unknown status", 0});
        if (status != YADDNSC_STATUS_OK) {
            if (!detail::has_valid_error(c_error) || c_error.status != status)
                return std::unexpected(
                    HttpError{YADDNSC_STATUS_INTERNAL_ERROR, "host returned an invalid error report", 0});
            return std::unexpected(
                HttpError{status, std::string(detail::to_view(c_error.message)), c_error.retry_after_seconds});
        }
        if (!detail::has_valid_response(c_response))
            return std::unexpected(
                HttpError{YADDNSC_STATUS_INTERNAL_ERROR, "host returned an invalid HTTP response", 0});
        HttpResponse response;
        response.status_code = c_response.status_code;
        response.body = detail::to_view(c_response.body);
        response.headers.reserve(c_response.header_count);
        for (std::size_t i = 0; i < c_response.header_count; ++i)
            response.headers.push_back(
                {detail::to_view(c_response.headers[i].name), detail::to_view(c_response.headers[i].value)});
        return response;
    }

private:
    const yaddnsc_host_services* services_;
    LogEnabledFn log_enabled_ = nullptr;
};

/// Request views and services borrow the host for one synchronous update.
class UpdateContext {
public:
    using LogEnabledFn = Services::LogEnabledFn;

    UpdateContext(const UpdateRequest& request, const yaddnsc_host_services* services) noexcept
        : UpdateContext(request, services, nullptr) {}

    UpdateContext(const UpdateRequest& request, const yaddnsc_host_services* services,
                  LogEnabledFn log_enabled) noexcept
        : request_(request), services_(services), log_enabled_(log_enabled) {}

    [[nodiscard]] const UpdateRequest& request() const noexcept { return request_; }

    [[nodiscard]] Services services() const noexcept { return Services{services_, log_enabled_}; }

    [[nodiscard]] ExchangeResult exchange(const HttpRequest& request) const { return services().exchange(request); }

    [[nodiscard]] bool is_cancelled() const noexcept { return services().is_cancelled(); }

private:
    UpdateRequest request_;
    const yaddnsc_host_services* services_;
    LogEnabledFn log_enabled_ = nullptr;
};

class Driver : public DriverHelpers {
public:
    virtual ~Driver() noexcept = default;
    /// Distinct instances may update concurrently. No C++ objects cross the ABI.
    virtual Result update(UpdateContext& context) = 0;
    /// Fresh-instance configuration check; must not perform HTTP.
    [[nodiscard]] virtual Result validate(std::string_view driver_param_json) const = 0;

protected:
    template<typename CheckResponse>
    static Result run_update(UpdateContext& context, std::string_view driver_name, const HttpRequest& request,
                             CheckResponse&& check_response,
                             const std::source_location& location = std::source_location::current()) {
        detail::log_update_request(context.services(), context.request(), driver_name, request, location);
        auto response = context.exchange(request);
        return detail::finish_update(context.services(), context.request(), response,
                                     std::forward<CheckResponse>(check_response), location);
    }
};

}  // namespace yaddnsc::sdk

#endif  // YADDNSC_SDK_DETAIL_DRIVER_TYPES_HPP
