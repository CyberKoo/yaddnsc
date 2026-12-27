//
// http — pure synchronous HTTP/1.x response header & trailer parsing.
//

#include "response_headers.h"

#include <array>
#include <charconv>
#include <system_error>
#include <utility>
#include <vector>  // IWYU pragma: keep — range-for over the std::vector returned by split

#include <picohttpparser.h>
#include <yaddnsc/util/string_util.hpp>

#include "infrastructure/http/protocol/field_chars.hpp"
#include "infrastructure/http/protocol/field_names.h"

namespace http::protocol {
namespace {

constexpr std::size_t MAX_HEADERS = 64;

[[nodiscard]] bool forbidden_trailer(const std::string_view name) noexcept {
    return yaddnsc::util::iequals(name, field::CONTENT_LENGTH) ||
           yaddnsc::util::iequals(name, field::TRANSFER_ENCODING) || yaddnsc::util::iequals(name, field::HOST) ||
           yaddnsc::util::iequals(name, field::CONNECTION) || yaddnsc::util::iequals(name, field::TRAILER) ||
           yaddnsc::util::iequals(name, field::UPGRADE);
}

[[nodiscard]] std::optional<unsigned> keep_alive_parameter(const std::string_view value,
                                                           const std::string_view wanted) {
    std::size_t pos = 0;
    while (pos <= value.size()) {
        const auto comma = value.find(',', pos);
        const auto parameter = comma == std::string_view::npos ? value.substr(pos) : value.substr(pos, comma - pos);
        const auto trimmed = yaddnsc::util::trim(parameter);
        const auto equals = trimmed.find('=');
        if (equals != std::string_view::npos &&
            yaddnsc::util::iequals(yaddnsc::util::trim(trimmed.substr(0, equals)), wanted)) {
            unsigned number{};
            const auto param = yaddnsc::util::trim(trimmed.substr(equals + 1));
            const auto [ptr, ec] = std::from_chars(param.data(), param.data() + param.size(), number);
            if (!param.empty() && ec == std::errc{} && ptr == param.data() + param.size()) {
                return number;
            }
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return std::nullopt;
}

enum class ResponseField {
    OTHER,
    CONTENT_LENGTH,
    CONNECTION,
    KEEP_ALIVE,
    TRANSFER_ENCODING,
};

[[nodiscard]] ResponseField classify_response_field(const std::string_view name) noexcept {
    if (yaddnsc::util::iequals(name, field::CONTENT_LENGTH)) {
        return ResponseField::CONTENT_LENGTH;
    }
    if (yaddnsc::util::iequals(name, field::CONNECTION)) {
        return ResponseField::CONNECTION;
    }
    if (yaddnsc::util::iequals(name, field::KEEP_ALIVE)) {
        return ResponseField::KEEP_ALIVE;
    }
    if (yaddnsc::util::iequals(name, field::TRANSFER_ENCODING)) {
        return ResponseField::TRANSFER_ENCODING;
    }
    return ResponseField::OTHER;
}

[[nodiscard]] std::expected<void, Error> apply_content_length(const std::string_view value, HeaderOutcome& out) {
    const auto trimmed = yaddnsc::util::trim(value);
    std::size_t size = 0;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), size);
    if (trimmed.empty() || ec != std::errc{} || ptr != trimmed.data() + trimmed.size()) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "invalid Content-Length header"});
    }
    if (out.has_content_length && out.content_length != size) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "conflicting Content-Length headers"});
    }
    out.content_length = size;
    out.has_content_length = true;
    return {};
}

[[nodiscard]] std::expected<void, Error> apply_connection(const std::string_view value, HeaderOutcome& out) {
    if (!valid_token_list(value)) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "invalid Connection header"});
    }
    out.connection_close |= has_token(value, "close");
    out.connection_keep_alive |= has_token(value, "keep-alive");
    return {};
}

[[nodiscard]] std::expected<void, Error> apply_keep_alive(const std::string_view value, HeaderOutcome& out) {
    if (const auto max = keep_alive_parameter(value, "max")) {
        out.keep_alive_max = max;
    }
    if (const auto timeout = keep_alive_parameter(value, "timeout")) {
        out.keep_alive_timeout = timeout;
    }
    return {};
}

[[nodiscard]] std::expected<void, Error> apply_transfer_encoding(const std::string_view value, HeaderOutcome& out) {
    if (out.has_transfer_encoding) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "multiple Transfer-Encoding headers"});
    }
    if (!yaddnsc::util::iequals(yaddnsc::util::trim(value), "chunked")) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "unsupported Transfer-Encoding"});
    }
    out.has_transfer_encoding = true;
    out.is_chunked = true;
    return {};
}

}  // namespace

bool has_bare_lf(const std::string_view value) noexcept {
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\n' && (i == 0 || value[i - 1] != '\r')) {
            return true;
        }
    }
    return false;
}

std::expected<std::multimap<std::string, std::string>, Error> parse_trailers(const std::string_view bytes) {
    const bool empty = bytes.starts_with("\r\n");
    const auto end = empty ? 0 : bytes.find("\r\n\r\n");
    if (end == std::string_view::npos) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "incomplete chunked trailers"});
    }

    std::multimap<std::string, std::string> trailers;
    if (!empty) {
        std::array<phr_header, MAX_HEADERS> fields{};
        std::size_t field_count = fields.size();
        const auto parsed = phr_parse_headers(bytes.data(), end + 4, fields.data(), &field_count, 0);
        if (parsed < 0 || static_cast<std::size_t>(parsed) != end + 4) {
            return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "malformed chunked trailers"});
        }
        for (std::size_t i = 0; i < field_count; ++i) {
            const auto name = std::string_view(fields[i].name, fields[i].name_len);
            const auto value = yaddnsc::util::trim(std::string_view(fields[i].value, fields[i].value_len));
            if (!is_token(name) || forbidden_trailer(name) || !is_field_value(value)) {
                return std::unexpected(
                    Error{ErrorCode::RESPONSE_PARSE_FAILED, "malformed, forbidden, or unsafe chunked trailer"});
            }
            trailers.emplace(name, value);
        }
    }
    return trailers;
}

HeaderOutcome parse_headers(const std::string_view buffer, const Limits& limits) {
    HeaderOutcome out;

    int status = 0;
    int minor_version = 0;
    const char* message = nullptr;
    std::size_t message_length = 0;
    std::array<phr_header, MAX_HEADERS> headers{};
    std::size_t header_count = MAX_HEADERS;

    const auto parsed = phr_parse_response(buffer.data(), buffer.size(), &minor_version, &status, &message,
                                           &message_length, headers.data(), &header_count, 0);
    if (parsed == -2) {
        out.parse_status = HeaderParseStatus::INCOMPLETE;
        return out;
    }
    if (parsed == -1) {
        out.error = {ErrorCode::RESPONSE_PARSE_FAILED, "malformed response headers"};
        return out;
    }
    if (minor_version != 0 && minor_version != 1) {
        out.error = {ErrorCode::RESPONSE_PARSE_FAILED, "unsupported HTTP version"};
        return out;
    }

    out.parse_status = HeaderParseStatus::OK;
    out.status = status;
    out.minor_version = minor_version;
    out.header_end = static_cast<std::size_t>(parsed);

    for (std::size_t i = 0; i < header_count; ++i) {
        const auto name = std::string_view(headers[i].name, headers[i].name_len);
        const auto value = std::string_view(headers[i].value, headers[i].value_len);
        if (!is_token(name) || !is_field_value(value)) {
            out.parse_status = HeaderParseStatus::ERROR;
            out.error = {ErrorCode::RESPONSE_PARSE_FAILED, "invalid response header"};
            return out;
        }

        std::expected<void, Error> applied{};
        switch (classify_response_field(name)) {
            case ResponseField::CONTENT_LENGTH:
                applied = apply_content_length(value, out);
                break;
            case ResponseField::CONNECTION:
                applied = apply_connection(value, out);
                break;
            case ResponseField::KEEP_ALIVE:
                applied = apply_keep_alive(value, out);
                break;
            case ResponseField::TRANSFER_ENCODING:
                applied = apply_transfer_encoding(value, out);
                break;
            case ResponseField::OTHER:
                break;
        }
        if (!applied) {
            out.parse_status = HeaderParseStatus::ERROR;
            out.error = std::move(applied.error());
            return out;
        }

        out.headers.emplace(name, yaddnsc::util::trim(value));
    }

    if (out.connection_close && out.connection_keep_alive) {
        out.parse_status = HeaderParseStatus::ERROR;
        out.error = {ErrorCode::RESPONSE_PARSE_FAILED, "conflicting Connection directives"};
        return out;
    }
    if (out.has_content_length && out.has_transfer_encoding) {
        out.parse_status = HeaderParseStatus::ERROR;
        out.error = {ErrorCode::RESPONSE_PARSE_FAILED, "response mixes Content-Length and Transfer-Encoding"};
        return out;
    }
    if (out.minor_version == 0 && out.is_chunked) {
        out.parse_status = HeaderParseStatus::ERROR;
        out.error = {ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/1.0 response uses chunked encoding"};
        return out;
    }
    if (out.has_content_length && out.content_length > limits.max_body_bytes) {
        out.parse_status = HeaderParseStatus::ERROR;
        out.error = {ErrorCode::BODY_TOO_LARGE, "Content-Length exceeds limit"};
        return out;
    }
    return out;
}

BodyFraming body_framing(const HeaderOutcome& headers, const Method method) noexcept {
    if (headers.status == 205) {
        return BodyFraming::ZERO_LENGTH;
    }
    if (method == Method::HEAD || headers.status == 204 || headers.status == 304) {
        return BodyFraming::ABSENT;
    }
    if (headers.has_content_length) {
        return BodyFraming::FIXED;
    }
    if (headers.is_chunked) {
        return BodyFraming::CHUNKED;
    }
    return BodyFraming::UNTIL_EOF;
}

}  // namespace http::protocol
