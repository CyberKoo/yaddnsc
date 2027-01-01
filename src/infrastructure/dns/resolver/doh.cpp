#include "doh.h"

#include <algorithm>
#include <array>
#include <coroutine>  // IWYU pragma: keep — coroutine lowering
#include <expected>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>
#include <yaddnsc/util/format.hpp>
#include <yaddnsc/util/string_util.hpp>

#include "domain/error/dns_error.h"
#include "infrastructure/dns/codec/framing.hpp"
#include "infrastructure/dns/codec/query_util.hpp"
#include "infrastructure/dns/codec/util.hpp"
#include "infrastructure/dns/codec/validator.h"
#include "infrastructure/dns/resolver/query_budget.hpp"
#include "infrastructure/http/connection_pool.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/exchange.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/transport/options.h"
#include "support/fmt.hpp"
#include "support/redact.hpp"
#include "support/uri/uri.h"

namespace dns {
namespace {
constexpr std::array<unsigned char, 9> ALPN_HTTP_1_1 = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};

[[nodiscard]] domain::DnsErrorInfo map_http_error(http::Error error) {
    switch (error.code) {
        case http::ErrorCode::RESPONSE_PARSE_FAILED:
        case http::ErrorCode::UNSUPPORTED_PROTOCOL:
        case http::ErrorCode::HEADERS_TOO_LARGE:
        case http::ErrorCode::BODY_TOO_LARGE:
        case http::ErrorCode::INVALID_REQUEST:
        case http::ErrorCode::REDIRECT_LIMIT_EXCEEDED:
            return {domain::DnsError::PARSE, std::move(error.message)};
        case http::ErrorCode::INVALID_URL:
            return {domain::DnsError::CONFIG, std::move(error.message)};
        default:
            return {domain::DnsError::CONNECTION, std::move(error.message)};
    }
}

[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query_once(
    const http::Options& options, http::ConnectionPool& pool, const std::string& url,
    [[maybe_unused]] const std::uint64_t resolver_id, std::string host, const domain::RecordKind kind) {
    // RFC 8484 §4.1: Message ID SHOULD be 0 to maximize HTTP cacheability.
    auto query_bytes = dns::build_padded_query(host, to_record_type(kind), std::uint16_t{0});
    if (!query_bytes) {
        co_return std::unexpected(std::move(query_bytes.error()));
    }
    http::Request request;
    request.method = http::Method::POST;
    request.replay_safe = true;
    request.content_type = "application/dns-message";
    request.headers.emplace("Accept", "application/dns-message");
    request.set_body(*query_bytes);

    auto response = co_await http::exchange(url, request, options, &pool);
    if (!response) {
        co_return std::unexpected(map_http_error(std::move(response.error())));
    }
    if (response->status() < 200 || response->status() >= 300) {
        co_return std::unexpected(domain::DnsErrorInfo{
            response->status() >= 500 || response->status() == 429 ? domain::DnsError::RETRY
                                                                   : domain::DnsError::SERVER_REFUSED,
            fmt::format("DoH endpoint returned HTTP status {}", response->status())});
    }
    const std::string_view content_type = response->first_header("content-type").value_or(std::string_view{});
    const auto media_type = yaddnsc::util::trim(content_type.substr(0, content_type.find(';')));
    if (!yaddnsc::util::iequals(media_type, "application/dns-message")) {
        co_return std::unexpected(domain::DnsErrorInfo{
            domain::DnsError::PARSE, fmt::format(R"(DoH endpoint returned a missing or unexpected Content-Type: "{}")",
                                                 content_type.empty() ? "<missing>" : content_type)});
    }
    const auto octets = response->bytes();
    if (auto valid = validator::validate_complete_response(*query_bytes, octets, "DoH endpoint"); !valid) {
        co_return std::unexpected(std::move(valid.error()));
    }
    std::vector<std::uint8_t> body(octets.begin(), octets.end());
    SPDLOG_TRACE(R"(Resolver #{} query succeeded ({} bytes) for "{}")", resolver_id, body.size(), host);
    co_return body;
}
}  // namespace

DohResolver::DohResolver(const DohEndpoint& endpoint, http::Options options, Policy policy)
    : DohResolver(endpoint.uri, std::move(options), policy) {}

DohResolver::DohResolver(const support::Uri& endpoint, http::Options options, Policy policy)
    : url_(support::make_absolute_url(
          endpoint.get_schema(), endpoint.get_host(),
          static_cast<std::uint16_t>(endpoint.get_port() > 0 ? endpoint.get_port()
                                                             : (endpoint.get_schema() == "https" ? 443 : 80)),
          endpoint.target())),
      policy_(policy) {
    if ((endpoint.get_schema() != "http" && endpoint.get_schema() != "https") || endpoint.get_host().empty()) {
        throw std::invalid_argument(fmt::format(R"(invalid DoH endpoint URL: "{}")", support::redacted_url(url_)));
    }
    if (options.h2_runtime == nullptr && options.tls.alpn_proto.empty()) {
        options.tls.alpn_proto.assign(ALPN_HTTP_1_1.begin(), ALPN_HTTP_1_1.end());
    }
    options.follow_redirects = false;
    options.limits.max_body_bytes = std::min(options.limits.max_body_bytes, MAX_RESPONSE_SIZE);
    if (options.connect_timeout.count() <= 0 || options.connect_timeout > policy_.connect_budget) {
        options.connect_timeout = policy_.connect_budget;
    }
    options_ = std::make_unique<http::Options>(std::move(options));
    pool_ = std::make_unique<http::ConnectionPool>();
}

DohResolver::~DohResolver() = default;

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DohResolver::query(
    std::string host, const domain::RecordKind kind) {
    co_return co_await detail::bounded_query(
        [this, &host, kind]() { return query_once(*options_, *pool_, url_, id(), std::move(host), kind); }, policy_);
}

void DohResolver::close() noexcept {
    if (pool_ != nullptr) {
        pool_->close();
    }
}

}  // namespace dns
