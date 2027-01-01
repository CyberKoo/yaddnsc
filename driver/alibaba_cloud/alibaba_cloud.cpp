#include "alibaba_cloud.h"

#include <algorithm>
#include <chrono>
#include <expected>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <yaddnsc/sdk/async_driver.hpp>
#include <yaddnsc/sdk/driver_abi.h>
#include <yaddnsc/sdk/driver_common.hpp>
#include <yaddnsc/sdk/format.hpp>
#include <yaddnsc/sdk/log.hpp>
#include <yaddnsc/sdk/run_update.hpp>
#include <yaddnsc/sdk/signing.hpp>
#include <yaddnsc/sdk/upstream_failure.hpp>
#include <yaddnsc/sdk/url_encode.hpp>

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

namespace {

// ── Helpers ──────────────────────────────────────────────────────────────

/// Alibaba Cloud API endpoint.
constexpr std::string_view API_URL = "https://alidns.aliyuncs.com/";

/// API version for Alidns.
constexpr std::string_view API_VERSION = "2015-01-09";

/// Driver name for request logging.
constexpr std::string_view DRIVER_NAME = "alibaba_cloud";

/// Subject of the shared rejection messages.
constexpr std::string_view REJECTION_SUBJECT = "Alibaba Cloud API request";

/// Generate an ISO 8601 timestamp in Alibaba Cloud format: "YYYY-MM-DDTHH:MM:SSZ".
[[nodiscard]] std::string alibaba_timestamp() {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return fmt::format("{:%Y-%m-%dT%H:%M:%SZ}", now);
}

/// Generate a unique SignatureNonce for each request.
[[nodiscard]] std::string generate_nonce() {
    // Combine high-resolution clock with a random component for uniqueness.
    auto now = std::chrono::high_resolution_clock::now();
    auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();

    std::random_device rd;
    std::mt19937_64 gen(rd());
    auto extra = gen();

    return fmt::format("{:020}{:020}", nanos, extra);
}

// ── Alibaba Cloud RPC signature ──────────────────────────────────────────

/// Sort the parameter map by key (lexicographic order as required by Alibaba).
using ParamList = std::vector<std::pair<std::string, std::string>>;

/// Build the canonical query string: URL-encoded key=value pairs sorted by key.
[[nodiscard]] std::string build_canonical_query(const ParamList& params) {
    std::size_t estimated = 0;
    for (const auto& [key, value] : params) {
        estimated += key.size() + value.size() + 2;
    }
    std::string result;
    result.reserve(estimated);
    bool first = true;
    for (const auto& [key, value] : params) {
        if (!first)
            result += '&';
        result += yaddnsc::sdk::url_encode(key);
        result += '=';
        result += yaddnsc::sdk::url_encode(value);
        first = false;
    }
    return result;
}

/// Compute the Alibaba Cloud RPC signature string.
///
/// StringToSign = HTTPMethod + "&" + percentEncode("/") + "&" +
///                percentEncode(canonical_query)
///
/// Signature = Base64(HMAC-SHA1(StringToSign, SecretAccessKey + "&"))
[[nodiscard]] std::string compute_signature(std::string_view secret_access_key, std::string_view http_method,
                                            std::string_view canonical_query) {
    // Build string to sign ("/" percent-encoded is always "%2F").
    constexpr std::string_view ENCODED_PATH = "%2F";
    auto encoded_query = yaddnsc::sdk::url_encode(canonical_query);
    auto string_to_sign = fmt::format("{}&{}&{}", http_method, ENCODED_PATH, encoded_query);

    // HMAC-SHA1 with key = secret + "&".
    auto key_str = fmt::format("{}&", secret_access_key);
    auto hmac_result = yaddnsc::sdk::signing::hmac_sha1(yaddnsc::sdk::signing::as_bytes(key_str),
                                                        yaddnsc::sdk::signing::as_bytes(string_to_sign));

    // Base64 encode and return.
    return yaddnsc::sdk::signing::base64_encode(hmac_result);
}

}  // anonymous namespace

YADDNSC_DEFINE_ASYNC_DRIVER(AlibabaCloudDriver, "alibaba_cloud", "Updates DNS records via the Alibaba Cloud DNS API",
                            "Kotarou", "1.1.0", YADDNSC_DRIVER_CAPABILITY_A | YADDNSC_DRIVER_CAPABILITY_AAAA)

AlibabaParams AlibabaCloudDriver::parse_params(std::string_view json) {
    auto cfg = parse_config<AlibabaParams>(json);
    require_non_empty("access_key_id", cfg.access_key_id);
    require_non_empty("access_key_secret", cfg.access_key_secret);
    require_non_empty("record_id", cfg.record_id);
    optional_non_negative("ttl", cfg.ttl);
    return cfg;
}

Result AlibabaCloudDriver::validate(std::string_view driver_param_json) const {
    return validate_via(driver_param_json, parse_params);
}

Task<Result> AlibabaCloudDriver::update(AsyncUpdateContext& context) {
    const auto& params = context.request();
    const auto cfg = parse_params(params.driver_param_json);

    HttpRequest request = generate_request(cfg, params);

    return run_update(context, DRIVER_NAME, std::move(request), check_response);
}

HttpRequest AlibabaCloudDriver::generate_request(const AlibabaParams& cfg, const yaddnsc::sdk::UpdateRequest& ctx) {
    auto ttl = cfg.ttl.value_or(600);

    // Build the common parameters (all RPC requests include these).
    ParamList params;
    params.reserve(13);
    params.emplace_back("Action", "UpdateDomainRecord");
    params.emplace_back("Format", "JSON");
    params.emplace_back("Version", std::string(API_VERSION));
    params.emplace_back("AccessKeyId", cfg.access_key_id);
    params.emplace_back("SignatureMethod", "HMAC-SHA1");
    params.emplace_back("SignatureVersion", "1.0");
    params.emplace_back("SignatureNonce", generate_nonce());
    params.emplace_back("Timestamp", alibaba_timestamp());

    // UpdateDomainRecord specific parameters.
    params.emplace_back("RecordId", cfg.record_id);
    params.emplace_back("RR", ctx.subdomain);
    params.emplace_back("Type", ctx.record_type);
    params.emplace_back("Value", ctx.ip_address);
    params.emplace_back("TTL", std::to_string(ttl));

    // Sort by key name (required for Alibaba Cloud RPC signature).
    std::sort(params.begin(), params.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    // Build the canonical query string and compute the signature.
    auto canonical_query = build_canonical_query(params);

    // Note: Alibaba Cloud uses "POST" as the HTTP method in the string to sign,
    // even though the actual query is sent as form-encoded body.
    auto signature = compute_signature(cfg.access_key_secret, "POST", canonical_query);

    // Append the signature (not URL-encoded again — it's already in canonical form).
    canonical_query += '&';
    canonical_query += "Signature=";
    canonical_query += yaddnsc::sdk::url_encode(signature);

    // Assemble the request.
    HttpRequest request{};
    request.url = std::string(API_URL);
    request.body = std::move(canonical_query);
    request.content_type = "application/x-www-form-urlencoded";
    request.method = Method::POST;

    return request;
}

Result AlibabaCloudDriver::check_response(const AsyncHttpResponse& response, const AsyncServices& services) {
    yaddnsc::sdk::log_response_body(services, response);

    if (response.status_code == 200) {
        // On success, Alibaba DNS returns JSON with RecordId.
        if (auto result = parse_response<AlibabaUpdateResponse>(response.body)) {
            YADDNSC_ASYNC_SDK_LOG_DEBUG(services, R"(DNS record updated successfully, record ID "{}")",
                                        result->record_id);
            return {};
        }

        // If we can't parse the expected success response, try error format.
        return yaddnsc::sdk::reject_with_error(services, response, "Failed to parse Alibaba Cloud API response");
    }

    // 429 and 5xx are retried by the next update cycle; the rest needs operator action.
    if (auto rejection = yaddnsc::sdk::transient_rejection(services, response, REJECTION_SUBJECT)) {
        return std::unexpected(std::move(*rejection));
    }

    // Error responses include JSON with Code and Message.
    if (!response.body.empty()) {
        if (auto result = parse_response<AlibabaErrorResponse>(response.body)) {
            return yaddnsc::sdk::reject_with_error(
                services, response, fmt::format("Alibaba Cloud API error {}: {}", result->code, result->message));
        }
    }

    return std::unexpected(yaddnsc::sdk::status_rejection(services, response, REJECTION_SUBJECT));
}
