#include "headers.h"

#include <charconv>
#include <cstddef>
#include <expected>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <yaddnsc/util/string_util.hpp>

#include "infrastructure/http/protocol/field_chars.hpp"
#include "infrastructure/http/protocol/field_names.h"

namespace http::protocol {

namespace {

constexpr std::size_t HPACK_ENTRY_OVERHEAD = 32;
constexpr std::string_view PSEUDO_METHOD = ":method";
constexpr std::string_view PSEUDO_SCHEME = ":scheme";
constexpr std::string_view PSEUDO_AUTHORITY = ":authority";
constexpr std::string_view PSEUDO_PATH = ":path";
constexpr std::string_view PSEUDO_STATUS = ":status";
constexpr std::string_view FIELD_TE = "te";
constexpr std::string_view FIELD_PROXY_CONNECTION = "proxy-connection";
constexpr std::string_view FIELD_AUTHORIZATION = "authorization";
constexpr std::string_view FIELD_PROXY_AUTHORIZATION = "proxy-authorization";
constexpr std::string_view FIELD_COOKIE = "cookie";
constexpr std::string_view TE_TRAILERS = "trailers";

[[nodiscard]] bool has_ascii_whitespace(const std::string_view value) noexcept {
    for (const auto ch : value) {
        if (ch == ' ' || ch == '\t') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool has_ascii_upper(const std::string_view value) noexcept {
    for (const auto ch : value) {
        if (ch >= 'A' && ch <= 'Z') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_ascii_digit(const char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

[[nodiscard]] std::string to_ascii_lower(const std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const auto ch : value) {
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch + ('a' - 'A')));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

[[nodiscard]] std::expected<std::size_t, Error> parse_strict_size(const std::string_view value) {
    if (value.empty()) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "Empty content-length header"});
    }
    for (const auto ch : value) {
        if (!is_ascii_digit(ch)) {
            return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "Invalid content-length header"});
        }
    }
    std::size_t parsed = 0;
    const auto* begin = value.data();
    const auto* end = begin + value.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, 10);
    if (ec != std::errc{} || ptr != end) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "content-length header out of range"});
    }
    return parsed;
}

}  // namespace

std::size_t hpack_entry_size(const std::string_view name, const std::string_view value) noexcept {
    constexpr auto MAX_SIZE = std::numeric_limits<std::size_t>::max();
    std::size_t total = HPACK_ENTRY_OVERHEAD;
    if (name.size() > MAX_SIZE - total) {
        return MAX_SIZE;
    }
    total += name.size();
    if (value.size() > MAX_SIZE - total) {
        return MAX_SIZE;
    }
    return total + value.size();
}

bool is_sensitive_header_name(const std::string_view lower_name) noexcept {
    return lower_name == FIELD_AUTHORIZATION || lower_name == FIELD_PROXY_AUTHORIZATION || lower_name == FIELD_COOKIE;
}

bool is_forbidden_h2_header_name(const std::string_view lower_name) noexcept {
    return lower_name == field::CONNECTION || lower_name == field::KEEP_ALIVE || lower_name == FIELD_PROXY_CONNECTION ||
           lower_name == field::TRANSFER_ENCODING || lower_name == field::UPGRADE;
}

std::expected<H2RequestHeaders, Error> build_h2_request_headers(const WireRequest& request,
                                                                const std::string_view scheme,
                                                                const std::string_view authority) {
    if (scheme != "http" && scheme != "https") {
        return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "HTTP/2 scheme must be 'http' or 'https'"});
    }
    if (authority.empty() || !is_field_value(authority) || has_ascii_whitespace(authority)) {
        return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "Invalid HTTP/2 :authority header"});
    }
    const bool valid_options_star = request.method == Method::OPTIONS && request.target == "*";
    if (request.target.empty() || !is_field_value(request.target) || has_ascii_whitespace(request.target) ||
        (request.target.front() != '/' && !valid_options_star)) {
        return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "Invalid HTTP/2 :path header"});
    }

    H2RequestHeaders out;
    out.fields.reserve(4 + request.headers.size());
    out.fields.push_back({std::string(PSEUDO_METHOD), std::string(method_name(request.method)), false});
    out.fields.push_back({std::string(PSEUDO_SCHEME), std::string(scheme), false});
    out.fields.push_back({std::string(PSEUDO_AUTHORITY), std::string(authority), false});
    out.fields.push_back({std::string(PSEUDO_PATH), request.target, false});

    for (const auto& [name, value] : request.headers) {
        if (name.empty() || name.front() == ':' || !is_token(name)) {
            return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "Invalid HTTP/2 request header name"});
        }
        if (!is_field_value(value)) {
            return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "Invalid HTTP/2 request header value"});
        }

        std::string lower = to_ascii_lower(name);
        if (lower == field::HOST || is_forbidden_h2_header_name(lower)) {
            continue;
        }
        if (lower == FIELD_TE) {
            if (!yaddnsc::util::iequals(yaddnsc::util::trim(value), TE_TRAILERS)) {
                return std::unexpected(
                    Error{ErrorCode::INVALID_REQUEST, "HTTP/2 TE header may only have value 'trailers'"});
            }
            out.fields.push_back({std::string(FIELD_TE), std::string(TE_TRAILERS), false});
            continue;
        }
        const bool sensitive = is_sensitive_header_name(lower);
        out.fields.push_back({std::move(lower), value, sensitive});
    }

    return out;
}

std::expected<int, Error> parse_h2_status(const std::string_view value) {
    if (value.size() != 3 || !is_ascii_digit(value[0]) || !is_ascii_digit(value[1]) || !is_ascii_digit(value[2])) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "Invalid HTTP/2 :status pseudo-header"});
    }
    const int status = (value[0] - '0') * 100 + (value[1] - '0') * 10 + (value[2] - '0');
    if (status < 100 || status > 599) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/2 :status out of range"});
    }
    return status;
}

std::expected<void, Error> validate_h2_response_header(const std::string_view name, const std::string_view value,
                                                       const bool in_trailers) {
    if (name.empty()) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "Empty HTTP/2 response header name"});
    }
    if (!is_field_value(value)) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "Invalid HTTP/2 response header value"});
    }
    if (name.front() == ':') {
        if (in_trailers || name != PSEUDO_STATUS) {
            return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "Unexpected HTTP/2 pseudo-header"});
        }
        return {};
    }
    if (!is_token(name) || has_ascii_upper(name)) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "Invalid HTTP/2 response header name"});
    }
    if (is_forbidden_h2_header_name(name) || name == FIELD_TE) {
        return std::unexpected(
            Error{ErrorCode::RESPONSE_PARSE_FAILED, "Forbidden connection-specific HTTP/2 response header"});
    }
    return {};
}

std::expected<std::optional<std::size_t>, Error> parse_h2_content_length(
    const std::multimap<std::string, std::string>& headers) {
    const auto [begin, end] = headers.equal_range(std::string(field::CONTENT_LENGTH));
    std::optional<std::size_t> result;
    for (auto it = begin; it != end; ++it) {
        const auto parsed = parse_strict_size(it->second);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        if (!result.has_value()) {
            result = *parsed;
        } else if (*result != *parsed) {
            return std::unexpected(
                Error{ErrorCode::RESPONSE_PARSE_FAILED, "Conflicting HTTP/2 content-length headers"});
        }
    }
    return result;
}

}  // namespace http::protocol
