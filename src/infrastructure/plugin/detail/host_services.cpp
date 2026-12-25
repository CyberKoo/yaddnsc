#include "host_services.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <yaddnsc/sdk/driver_abi.h>

#include "application/ports/log_level.h"
#include "infrastructure/http/types.h"
#include "infrastructure/logging/external_logger.h"
#include "infrastructure/plugin/detail/abi_string.h"

namespace plugin::detail {

app::LogLevel to_log_level(yaddnsc_log_level level) noexcept {
    switch (level) {
        case YADDNSC_LOG_TRACE:
            return app::LogLevel::TRACE;
        case YADDNSC_LOG_DEBUG:
            return app::LogLevel::DEBUG;
        case YADDNSC_LOG_INFO:
            return app::LogLevel::INFO;
        case YADDNSC_LOG_WARN:
            return app::LogLevel::WARN;
        case YADDNSC_LOG_ERROR:
            return app::LogLevel::ERROR;
        default:
            return app::LogLevel::INFO;
    }
}

std::optional<http::Method> to_http_method(yaddnsc_http_method method) noexcept {
    switch (method) {
        case YADDNSC_HTTP_GET:
            return http::Method::GET;
        case YADDNSC_HTTP_POST:
            return http::Method::POST;
        case YADDNSC_HTTP_PUT:
            return http::Method::PUT;
        case YADDNSC_HTTP_DELETE:
            return http::Method::DELETE;
        case YADDNSC_HTTP_PATCH:
            return http::Method::PATCH;
        case YADDNSC_HTTP_HEAD:
            return http::Method::HEAD;
        case YADDNSC_HTTP_OPTIONS:
            return http::Method::OPTIONS;
        default:
            return std::nullopt;
    }
}

std::expected<http::Method, std::string_view> validate_http_request(const yaddnsc_http_request& request) noexcept {
    if (request.struct_size < YADDNSC_HTTP_REQUEST_MIN_SIZE) {
        return std::unexpected("http request struct_size too small");
    }
    if (!yaddnsc_string_is_valid(request.url) || request.url.size == 0) {
        return std::unexpected("request url must not be empty");
    }
    const auto method = to_http_method(request.method);
    if (!method.has_value()) {
        return std::unexpected("unknown http method");
    }
    if (!yaddnsc_http_header_array_is_valid(request.headers, request.header_count)) {
        return std::unexpected("header_count > 0 with null headers");
    }
    if (!yaddnsc_string_is_valid(request.content_type)) {
        return std::unexpected("invalid content_type view");
    }
    if (!yaddnsc_bytes_is_valid(request.body)) {
        return std::unexpected("body size > 0 with null body data");
    }
    for (std::size_t i = 0; i < request.header_count; ++i) {
        if (!yaddnsc_http_header_is_valid(request.headers[i])) {
            return std::unexpected("invalid HTTP header view");
        }
    }
    return *method;
}

std::pair<std::string, http::Request> copy_http_request(const yaddnsc_http_request& request,
                                                        const http::Method method) {
    std::string url(to_view(request.url));
    http::Request copied;
    copied.method = method;
    for (std::size_t i = 0; i < request.header_count; ++i) {
        copied.headers.emplace(std::string(to_view(request.headers[i].name)),
                               std::string(to_view(request.headers[i].value)));
    }
    if (request.body.data != nullptr) {
        copied.set_body(std::span<const std::uint8_t>(request.body.data, request.body.size));
    }
    copied.content_type = std::string(to_view(request.content_type));
    return {std::move(url), std::move(copied)};
}

yaddnsc_update_request make_update_request(const domain::DriverUpdateCommand& command,
                                           const std::string_view ip_address,
                                           const std::string_view record_kind) noexcept {
    return yaddnsc_update_request{
        .struct_size = static_cast<std::uint32_t>(sizeof(yaddnsc_update_request)),
        .ip_address = {ip_address.data(), ip_address.size()},
        .record_type = {record_kind.data(), record_kind.size()},
        .domain = {command.domain.data(), command.domain.size()},
        .subdomain = {command.subdomain.data(), command.subdomain.size()},
        .fqdn = {command.fqdn.data(), command.fqdn.size()},
        .driver_param_json = {reinterpret_cast<const std::uint8_t*>(command.driver_params.data()),
                              command.driver_params.size()},
    };
}

void write_error(yaddnsc_error* out_error, yaddnsc_status status, std::string_view message,
                 uint32_t retry_after_seconds) noexcept {
    if (out_error == nullptr || out_error->struct_size < YADDNSC_ERROR_MIN_SIZE) {
        return;
    }
    out_error->status = status;
    out_error->retry_after_seconds = retry_after_seconds;
    out_error->message = {message.data(), message.size()};
    out_error->struct_size = std::min(out_error->struct_size, static_cast<uint32_t>(sizeof(yaddnsc_error)));
}

void log_record(const logging::ExternalLogger& logger, yaddnsc_log_level level, yaddnsc_string message,
                const yaddnsc_source_location* location) {
    const app::LogLevel mapped = to_log_level(level);
    if (!logger.is_enabled(mapped)) {
        return;
    }
    const std::string_view file =
        (location != nullptr && location->file.data != nullptr) ? to_view(location->file) : std::string_view{};
    const int line = location != nullptr ? location->line : 0;
    const std::string_view function =
        (location != nullptr && location->function.data != nullptr) ? to_view(location->function) : std::string_view{};
    logger.log_external(mapped, to_view(message), file, line, function);
}

std::int32_t query_log_enabled(const logging::ExternalLogger& logger, const yaddnsc_log_level level) noexcept {
    try {
        return logger.is_enabled(to_log_level(level)) ? 1 : 0;
    } catch (...) {
        return 1;
    }
}

}  // namespace plugin::detail
