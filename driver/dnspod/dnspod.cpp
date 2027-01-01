#include "dnspod.h"

#include <algorithm>
#include <array>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>  // IWYU pragma: keep — sdk::HttpRequest aggregate init needs its std::vector member complete; clangd sees no spelled use

#include <yaddnsc/sdk/async_driver.hpp>
#include <yaddnsc/sdk/driver_abi.h>
#include <yaddnsc/sdk/driver_common.hpp>
#include <yaddnsc/sdk/form_encode.hpp>
#include <yaddnsc/sdk/format.hpp>
#include <yaddnsc/sdk/log.hpp>
#include <yaddnsc/sdk/redact.hpp>
#include <yaddnsc/sdk/run_update.hpp>
#include <yaddnsc/sdk/upstream_failure.hpp>

#include "config.hpp"
#include "response.hpp"

namespace fmt = yaddnsc::sdk::fmt;
using yaddnsc::sdk::AsyncHttpResponse;
using yaddnsc::sdk::AsyncServices;
using yaddnsc::sdk::AsyncUpdateContext;
using yaddnsc::sdk::Error;
using yaddnsc::sdk::HttpRequest;
using yaddnsc::sdk::Method;
using yaddnsc::sdk::Result;
using yaddnsc::sdk::Task;
using yaddnsc::sdk::UpdateRequest;
using yaddnsc::sdk::redact::truncate_for_log;

namespace {
constexpr std::string_view API_URL_CN = "https://dnsapi.cn/Record.Ddns";

constexpr std::string_view API_URL_GLOBAL = "https://api.dnspod.com/Record.Ddns";

constexpr std::string_view DRIVER_NAME = "dnspod";

/// Subject of the shared rejection messages.
constexpr std::string_view REJECTION_SUBJECT = "DNSPod API request";

constexpr std::array<std::pair<std::string_view, std::string_view>, 21> ERROR_CODES{{
    {"-15", "Domain got prohibited"},
    {"-8", "You need a upgrade for the domain you are acting for"},
    {"-7", "A domain of a company account need a upgrade first"},
    {"-4", "Not in this agent"},
    {"-3", "Invalid agent"},
    {"-2", "API used too frequently"},
    {"-1", "Login fails"},
    {"1", "Action completed successfully"},
    {"2", "POST method only"},
    {"3", "Unknown errors"},
    {"6", "Invalid user_id / Invalid domain id"},
    {"7", "You don't have the permission / User is not under this agent"},
    {"8", "Invalid record id"},
    {"21", "Domain got locked"},
    {"22", "Invalid sub domain"},
    {"23", "The number of the record level is up to limit"},
    {"24", "Invalid sub domain for general analysis"},
    {"25", "The number of poll is up to limit"},
    {"26", "Invalid record line"},
    {"85", "Account logged-on in another place and your request got rejected"},
    {"-99", "This API is not ready to be used"},
}};

[[nodiscard]] std::string encode_dnspod_form(
    const std::array<std::pair<std::string_view, std::string_view>, 9>& fields) {
    std::size_t estimated = 0;
    for (const auto& [key, value] : fields) {
        estimated += key.size() + value.size() + 2;
    }
    std::string out;
    out.reserve(estimated);
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i != 0) {
            out += '&';
        }
        yaddnsc::sdk::detail::append_form_component(out, fields[i].first);
        out += '=';
        yaddnsc::sdk::detail::append_form_component(out, fields[i].second);
    }
    return out;
}
}  // namespace

YADDNSC_DEFINE_ASYNC_DRIVER(DnsPodDriver, "dnspod", "Updates DNS records via the DNSPod API", "Kotarou", "2.1.0",
                            YADDNSC_DRIVER_CAPABILITY_A | YADDNSC_DRIVER_CAPABILITY_AAAA)

DnsPodParams DnsPodDriver::parse_params(std::string_view json) {
    auto cfg = parse_config<DnsPodParams>(json);
    require_non_empty("domain_id", cfg.domain_id);
    require_non_empty("record_id", cfg.record_id);
    require_non_empty("login_token", cfg.login_token);
    require_non_empty("record_line", cfg.record_line);
    require_non_empty("record_line_id", cfg.record_line_id);
    return cfg;
}

Result DnsPodDriver::validate(std::string_view driver_param_json) const {
    return validate_via(driver_param_json, parse_params);
}

Task<Result> DnsPodDriver::update(AsyncUpdateContext& context) {
    const auto& params = context.request();
    const auto cfg = parse_params(params.driver_param_json);

    auto request = generate_request(cfg, params);

    return run_update(context, DRIVER_NAME, std::move(request), check_response);
}

HttpRequest DnsPodDriver::generate_request(const DnsPodParams& cfg, const UpdateRequest& params) {
    // record_line: optional, with dynamic default based on global flag
    const std::string_view record_line = cfg.record_line
                                             ? std::string_view(*cfg.record_line)
                                             : std::string_view(cfg.global.value_or(false) ? "default" : "默认");
    const std::string_view record_line_id =
        cfg.record_line_id ? std::string_view(*cfg.record_line_id) : std::string_view("0");

    // Preserve lexicographic key order matching std::multimap<std::string, std::string>.
    const std::array<std::pair<std::string_view, std::string_view>, 9> fields{{
        {"domain_id", cfg.domain_id},
        {"format", "json"},
        {"login_token", cfg.login_token},
        {"record_id", cfg.record_id},
        {"record_line", record_line},
        {"record_line_id", record_line_id},
        {"record_type", params.record_type},
        {"sub_domain", params.subdomain},
        {"value", params.ip_address},
    }};

    HttpRequest request{};
    request.url = std::string(cfg.global.value_or(false) ? API_URL_GLOBAL : API_URL_CN);
    request.body = encode_dnspod_form(fields);
    request.content_type = "application/x-www-form-urlencoded";
    request.method = Method::POST;

    return request;
}

Result DnsPodDriver::check_response(const AsyncHttpResponse& response, const AsyncServices& services) {
    yaddnsc::sdk::log_response_body(services, response);

    auto resp = parse_response<DnsPodResponse>(response.body);
    if (resp && resp->status.has_value() && resp->status->code == "1") {
        if (resp->record.has_value()) {
            auto& record = resp->record.value();
            YADDNSC_ASYNC_SDK_LOG_DEBUG(services, R"(DNS record updated successfully, id {}, name "{}", value {})",
                                        record.id, record.name, record.value);
        }
        return {};
    }

    // 429 and 5xx are retried by the next update cycle; the rest needs operator action.
    if (auto rejection = yaddnsc::sdk::transient_rejection(services, response, REJECTION_SUBJECT)) {
        return std::unexpected(std::move(*rejection));
    }

    if (!resp) {
        return yaddnsc::sdk::reject_with_error(services, response, "Failed to parse DNSPod API response");
    }

    if (!resp->status.has_value()) {
        return yaddnsc::sdk::reject_with_error(
            services, response,
            fmt::format("DNSPod API returned an unknown error: {}", truncate_for_log(response.body)));
    }

    auto& status = resp->status.value();
    auto description = describe_error_code(status.code);
    return yaddnsc::sdk::reject_with_error(
        services, response,
        fmt::format("DNSPod API error code {} with message {}: {}", status.code, status.message, description));
}

std::string_view DnsPodDriver::describe_error_code(std::string_view code) {
    const auto it = std::ranges::find(ERROR_CODES, code, &std::pair<std::string_view, std::string_view>::first);
    return it != ERROR_CODES.end() ? it->second : "Unknown error code";
}
