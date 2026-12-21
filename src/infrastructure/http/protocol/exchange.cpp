//
// http — full HTTP/1.x request-response exchange over a net::Stream.
//

#include "exchange.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>  // IWYU pragma: keep — range-for over the std::vector returned by split

#include <picohttpparser.h>
#include <spdlog/spdlog.h>
#include <yaddnsc/util/string_util.hpp>

#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/field_chars.hpp"
#include "infrastructure/http/protocol/field_names.hpp"
#include "infrastructure/http/protocol/read_window.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/network/transport/stream.h"
#include "support/fmt.hpp"

namespace http::protocol {

namespace {

/// Maximum number of response header fields parsed per message.
constexpr std::size_t MAX_HEADERS = 64;

/// Read size for headers and body transfers.
constexpr std::size_t READ_CHUNK = 4096;

enum class HeaderParseStatus { OK, INCOMPLETE, ERROR };

/// Result of one incremental header-parse attempt.
struct HeaderOutcome {
    HeaderParseStatus parse_status = HeaderParseStatus::ERROR;
    int status = 0;              ///< Status code (valid when OK).
    int minor_version = 1;       ///< HTTP/1.x minor version.
    std::size_t header_end = 0;  ///< Offset of the body start (valid when OK).
    std::size_t content_length = 0;
    bool has_content_length = false;
    bool is_chunked = false;
    bool has_transfer_encoding = false;
    bool connection_close = false;
    bool connection_keep_alive = false;
    std::optional<unsigned> keep_alive_max;
    std::optional<unsigned> keep_alive_timeout;
    std::multimap<std::string, std::string> headers;
    Error error{ErrorCode::RESPONSE_PARSE_FAILED, {}};
};

/// "METHOD /path" for error messages — never the query string, which can carry
/// provider credentials.
[[nodiscard]] std::string stage_context(const WireRequest& request) {
    return fmt::format("{} {}", method_name(request.method), redacted_url(request.target));
}

[[nodiscard]] bool has_bare_lf(const std::string_view value) noexcept {
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\n' && (i == 0 || value[i - 1] != '\r')) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool forbidden_trailer(const std::string_view name) noexcept {
    return yaddnsc::util::iequals(name, field::CONTENT_LENGTH) ||
           yaddnsc::util::iequals(name, field::TRANSFER_ENCODING) || yaddnsc::util::iequals(name, field::HOST) ||
           yaddnsc::util::iequals(name, field::CONNECTION) || yaddnsc::util::iequals(name, field::TRAILER) ||
           yaddnsc::util::iequals(name, field::UPGRADE);
}

[[nodiscard]] std::optional<unsigned> keep_alive_parameter(const std::string_view value,
                                                           const std::string_view wanted) {
    for (const auto& parameter : yaddnsc::util::split(value, ",")) {
        const auto trimmed = yaddnsc::util::trim(parameter);
        const auto equals = trimmed.find('=');
        if (equals == std::string_view::npos ||
            !yaddnsc::util::iequals(yaddnsc::util::trim(trimmed.substr(0, equals)), wanted)) {
            continue;
        }
        unsigned number{};
        const auto field = yaddnsc::util::trim(trimmed.substr(equals + 1));
        const auto [ptr, ec] = std::from_chars(field.data(), field.data() + field.size(), number);
        if (!field.empty() && ec == std::errc{} && ptr == field.data() + field.size()) {
            return number;
        }
    }
    return std::nullopt;
}

struct ChunkedBody {
    std::string body;
    std::multimap<std::string, std::string> trailers;
};

[[nodiscard]] bool valid_chunk_extensions(const std::string_view extensions) noexcept {
    enum class ChunkExtState {
        EXPECT_SEMI,
        NAME_START,
        NAME,
        VALUE_START,
        TOKEN_VALUE,
        QUOTED_VALUE,
        QUOTED_ESCAPE,
        AFTER_QUOTED,
    };

    ChunkExtState state = ChunkExtState::EXPECT_SEMI;
    for (const char ch : extensions) {
        const std::string_view single{&ch, 1};
        switch (state) {
            case ChunkExtState::EXPECT_SEMI:
                if (ch != ';') {
                    return false;
                }
                state = ChunkExtState::NAME_START;
                break;
            case ChunkExtState::NAME_START:
                if (!is_token(single)) {
                    return false;
                }
                state = ChunkExtState::NAME;
                break;
            case ChunkExtState::NAME:
                if (is_token(single)) {
                    break;
                }
                if (ch == ';') {
                    state = ChunkExtState::NAME_START;
                } else if (ch == '=') {
                    state = ChunkExtState::VALUE_START;
                } else {
                    return false;
                }
                break;
            case ChunkExtState::VALUE_START:
                if (ch == '"') {
                    state = ChunkExtState::QUOTED_VALUE;
                } else if (is_token(single)) {
                    state = ChunkExtState::TOKEN_VALUE;
                } else {
                    return false;
                }
                break;
            case ChunkExtState::TOKEN_VALUE:
                if (is_token(single)) {
                    break;
                }
                if (ch == ';') {
                    state = ChunkExtState::NAME_START;
                } else {
                    return false;
                }
                break;
            case ChunkExtState::QUOTED_VALUE: {
                const auto byte = static_cast<unsigned char>(ch);
                if (byte == '"') {
                    state = ChunkExtState::AFTER_QUOTED;
                } else if (byte == '\\') {
                    state = ChunkExtState::QUOTED_ESCAPE;
                } else if (byte < 0x20 || byte == 0x7f) {
                    return false;
                }
                break;
            }
            case ChunkExtState::QUOTED_ESCAPE:
                state = ChunkExtState::QUOTED_VALUE;
                break;
            case ChunkExtState::AFTER_QUOTED:
                if (ch != ';') {
                    return false;
                }
                state = ChunkExtState::NAME_START;
                break;
        }
    }

    switch (state) {
        case ChunkExtState::EXPECT_SEMI:
        case ChunkExtState::NAME:
        case ChunkExtState::TOKEN_VALUE:
        case ChunkExtState::AFTER_QUOTED:
            return true;
        case ChunkExtState::NAME_START:
        case ChunkExtState::VALUE_START:
        case ChunkExtState::QUOTED_VALUE:
        case ChunkExtState::QUOTED_ESCAPE:
            return false;
    }
    std::unreachable();
}

[[nodiscard]] std::expected<std::size_t, Error> parse_chunk_size(const std::string_view line) {
    const auto separator = line.find(';');
    const auto digits = line.substr(0, separator);
    const auto extensions = separator == std::string_view::npos ? std::string_view{} : line.substr(separator);
    if (digits.empty() || !valid_chunk_extensions(extensions)) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "malformed chunk size or extension"});
    }
    std::size_t size{};
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), size, 16);
    if (ec != std::errc{} || ptr != digits.data() + digits.size()) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "invalid chunk size"});
    }
    return size;
}

/// Parse the trailer section at the front of `bytes`, leaving the remainder in
/// `rest`.
[[nodiscard]] std::expected<std::multimap<std::string, std::string>, Error> parse_trailers(const std::string_view bytes,
                                                                                           std::string& rest) {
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
    rest.assign(bytes.substr(empty ? 2 : end + 4));
    return trailers;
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
        // Conflicting duplicate Content-Length — a smuggling vector.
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
    // Only the single `chunked` coding is implemented: accepting
    // `gzip, chunked` without decoding gzip corrupts the representation
    // and is a smuggling hazard.
    if (!yaddnsc::util::iequals(yaddnsc::util::trim(value), "chunked")) {
        return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "unsupported Transfer-Encoding"});
    }
    out.has_transfer_encoding = true;
    out.is_chunked = true;
    return {};
}

/// Parse the accumulated bytes as response headers in a single pass.
[[nodiscard]] HeaderOutcome parse_headers(const std::string_view buffer, const Limits& limits) {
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

        out.headers.emplace(std::string(name), std::string(yaddnsc::util::trim(value)));
    }

    // RFC 7230 §3.3.3: Content-Length and Transfer-Encoding are mutually
    // exclusive, and Transfer-Encoding must end in `chunked`.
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

/// Read more bytes into `window`. A peer close mid-message is CONNECTION_LOST.
[[nodiscard]] coro::Task<std::expected<void, Error>> read_more(net::Stream& stream, ReadWindow& window,
                                                               const std::string_view context) {
    std::array<std::uint8_t, READ_CHUNK> buffer{};
    auto read = co_await stream.read_some(buffer);
    if (!read) {
        co_return std::unexpected(connection_error(context));
    }
    assert(*read > 0);
    window.append(reinterpret_cast<const char*>(buffer.data()), *read);
    co_return {};
}

/// Read a fixed-length body from the buffered prefix plus the stream.
[[nodiscard]] coro::Task<std::expected<std::string, Error>> read_fixed_body(net::Stream& stream, ReadWindow& window,
                                                                            const std::size_t total,
                                                                            const std::string_view context) {
    std::string body;
    body.reserve(total);

    const auto from_buffer = std::min(window.size(), total);
    body.assign(window.view().substr(0, from_buffer));
    window.consume(from_buffer);

    while (body.size() < total) {
        const auto needed = std::min(READ_CHUNK, total - body.size());
        std::array<std::uint8_t, READ_CHUNK> buffer{};
        auto read = co_await stream.read_some(std::span(buffer.data(), needed));
        if (!read) {
            co_return std::unexpected(connection_error(context));
        }
        assert(*read > 0);
        body.append(reinterpret_cast<const char*>(buffer.data()), *read);
    }
    co_return body;
}

/// Read a chunked body (RFC 9112 §7.1) with strict extensions and trailers.
[[nodiscard]] coro::Task<std::expected<ChunkedBody, Error>> read_chunked_body(net::Stream& stream, ReadWindow& window,
                                                                              const Limits& limits,
                                                                              const std::string_view context) {
    enum class ChunkReadState { SIZE_LINE, DATA, TRAILERS, DONE };

    ChunkedBody result;
    ChunkReadState state = ChunkReadState::SIZE_LINE;
    std::size_t current_chunk_size = 0;

    while (state != ChunkReadState::DONE) {
        switch (state) {
            case ChunkReadState::SIZE_LINE: {
                std::size_t line_end{};
                while ((line_end = window.view().find("\r\n")) == std::string_view::npos) {
                    if (has_bare_lf(window.view())) {
                        co_return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "malformed chunk delimiter"});
                    }
                    if (window.size() >= limits.max_header_bytes) {
                        co_return std::unexpected(Error{ErrorCode::HEADERS_TOO_LARGE, "chunk metadata exceeds limit"});
                    }
                    if (auto more = co_await read_more(stream, window, context); !more) {
                        co_return std::unexpected(std::move(more.error()));
                    }
                }
                if (line_end + 2 > limits.max_header_bytes) {
                    co_return std::unexpected(Error{ErrorCode::HEADERS_TOO_LARGE, "chunk metadata exceeds limit"});
                }
                auto chunk_size = parse_chunk_size(window.view().substr(0, line_end));
                if (!chunk_size) {
                    co_return std::unexpected(std::move(chunk_size.error()));
                }
                window.consume(line_end + 2);

                if (*chunk_size == 0) {
                    state = ChunkReadState::TRAILERS;
                } else {
                    if (*chunk_size > limits.max_body_bytes - result.body.size()) {
                        co_return std::unexpected(Error{ErrorCode::BODY_TOO_LARGE, "response body exceeds limit"});
                    }
                    current_chunk_size = *chunk_size;
                    state = ChunkReadState::DATA;
                }
                break;
            }
            case ChunkReadState::DATA: {
                while (window.size() < current_chunk_size || window.size() - current_chunk_size < 2) {
                    if (auto more = co_await read_more(stream, window, context); !more) {
                        co_return std::unexpected(std::move(more.error()));
                    }
                }
                const auto chunk = window.view();
                if (chunk[current_chunk_size] != '\r' || chunk[current_chunk_size + 1] != '\n') {
                    co_return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "malformed chunk delimiter"});
                }
                result.body.append(chunk.data(), current_chunk_size);
                window.consume(current_chunk_size + 2);
                state = ChunkReadState::SIZE_LINE;
                break;
            }
            case ChunkReadState::TRAILERS: {
                while (!window.view().starts_with("\r\n") && window.view().find("\r\n\r\n") == std::string_view::npos) {
                    if (has_bare_lf(window.view())) {
                        co_return std::unexpected(
                            Error{ErrorCode::RESPONSE_PARSE_FAILED, "malformed chunked trailers"});
                    }
                    if (window.size() >= limits.max_header_bytes) {
                        co_return std::unexpected(Error{ErrorCode::HEADERS_TOO_LARGE, "chunked trailers exceed limit"});
                    }
                    if (auto more = co_await read_more(stream, window, context); !more) {
                        co_return std::unexpected(std::move(more.error()));
                    }
                }
                const auto trailers_end =
                    window.view().starts_with("\r\n") ? std::size_t{2} : window.view().find("\r\n\r\n") + 4;
                if (trailers_end > limits.max_header_bytes) {
                    co_return std::unexpected(Error{ErrorCode::HEADERS_TOO_LARGE, "chunked trailers exceed limit"});
                }
                std::string rest;
                auto trailers = parse_trailers(window.view().substr(0, trailers_end), rest);
                if (!trailers) {
                    co_return std::unexpected(std::move(trailers.error()));
                }
                result.trailers = std::move(*trailers);
                window.consume(trailers_end);
                state = ChunkReadState::DONE;
                break;
            }
            case ChunkReadState::DONE:
                break;
        }
    }

    co_return result;
}

/// Read a close-delimited body: the body runs until the peer closes.
[[nodiscard]] coro::Task<std::expected<std::string, Error>> read_until_eof(net::Stream& stream, ReadWindow& window,
                                                                           const Limits& limits,
                                                                           const std::string_view context) {
    std::string body{window.view()};
    window.consume(window.size());

    for (;;) {
        if (body.size() > limits.max_body_bytes) {
            co_return std::unexpected(Error{ErrorCode::BODY_TOO_LARGE, "response body exceeds limit"});
        }
        std::array<std::uint8_t, READ_CHUNK> buffer{};
        auto read = co_await stream.read_some(buffer);
        if (!read) {
            if (read.error() == net::IoError::END_OF_STREAM) {
                co_return body;
            }
            co_return std::unexpected(connection_error(context));
        }
        assert(*read > 0);
        body.append(reinterpret_cast<const char*>(buffer.data()), *read);
    }
}

enum class BodyFraming {
    ABSENT,
    ZERO_LENGTH,
    FIXED,
    CHUNKED,
    UNTIL_EOF,
};

// Only these three statuses and HEAD carry no body here: 1xx was consumed
// above and 101 was just rejected, so neither can reach this decision.
[[nodiscard]] BodyFraming body_framing(const HeaderOutcome& headers, const Method method) noexcept {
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

// 205 must announce a zero-length body; consume whatever framing it
// used so the window stays aligned for the next exchange.
[[nodiscard]] coro::Task<std::expected<ChunkedBody, Error>> read_zero_length_body(net::Stream& stream,
                                                                                  ReadWindow& window,
                                                                                  const HeaderOutcome& headers,
                                                                                  const Limits& limits,
                                                                                  const std::string_view context) {
    if (headers.has_content_length && headers.content_length != 0) {
        co_return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "205 response has a non-empty body"});
    }
    if (headers.is_chunked) {
        auto chunked = co_await read_chunked_body(stream, window, limits, context);
        if (!chunked) {
            co_return std::unexpected(std::move(chunked.error()));
        }
        if (!chunked->body.empty()) {
            co_return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "205 response has a non-empty body"});
        }
        co_return chunked;
    }
    if (headers.has_content_length) {
        co_return ChunkedBody{};
    }
    if (headers.connection_close) {
        auto body = co_await read_until_eof(stream, window, limits, context);
        if (!body) {
            co_return std::unexpected(std::move(body.error()));
        }
        if (!body->empty()) {
            co_return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "205 response has a non-empty body"});
        }
        co_return ChunkedBody{};
    }
    co_return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "205 response lacks zero-length framing"});
}

}  // namespace

coro::Task<std::expected<RawResponse, Error>> exchange(net::Stream& stream, const WireRequest& request,
                                                       const Limits& limits, std::string& pending) {
    const std::string context = stage_context(request);

    // ── Send ──
    const auto wire = serialize(request);
    const auto* wire_bytes = reinterpret_cast<const std::uint8_t*>(wire.data());
    if (auto sent = co_await stream.send_all(std::span(wire_bytes, wire.size())); !sent) {
        co_return std::unexpected(connection_error(context));
    }

    // ── Read headers (incremental parse) ──
    ReadWindow window{pending};
    pending.clear();

    HeaderOutcome headers;
    std::size_t interim_responses = 0;
    bool headers_ready = false;
    while (!headers_ready) {
        headers = parse_headers(window.view(), limits);
        switch (headers.parse_status) {
            case HeaderParseStatus::OK:
                // A 1xx response other than 101 is interim: consume it and parse the
                // final response from the same stream. 101 never reaches body
                // framing (rejected below), so the interim branch stops here.
                if (headers.status >= 100 && headers.status < 200 && headers.status != 101) {
                    if (headers.has_content_length || headers.is_chunked) {
                        co_return std::unexpected(
                            Error{ErrorCode::RESPONSE_PARSE_FAILED, "interim response has body framing"});
                    }
                    if (interim_responses >= limits.max_interim_responses) {
                        co_return std::unexpected(
                            Error{ErrorCode::RESPONSE_PARSE_FAILED, "too many interim responses"});
                    }
                    ++interim_responses;
                    window.consume(headers.header_end);
                    continue;
                }
                headers_ready = true;
                break;
            case HeaderParseStatus::ERROR:
                co_return std::unexpected(std::move(headers.error));
            case HeaderParseStatus::INCOMPLETE: {
                if (window.size() >= limits.max_header_bytes) {
                    co_return std::unexpected(Error{ErrorCode::HEADERS_TOO_LARGE, "response headers exceed limit"});
                }
                std::array<std::uint8_t, READ_CHUNK> read_buffer{};
                const auto capacity = std::min(read_buffer.size(), limits.max_header_bytes - window.size());
                auto read = co_await stream.read_some(std::span(read_buffer.data(), capacity));
                if (!read) {
                    co_return std::unexpected(connection_error(context));
                }
                assert(*read > 0);
                window.append(reinterpret_cast<const char*>(read_buffer.data()), *read);
                break;
            }
        }
    }

    window.consume(headers.header_end);

    if (headers.status == 101) {
        co_return std::unexpected(Error{ErrorCode::UNSUPPORTED_PROTOCOL, "HTTP protocol upgrade is not supported"});
    }

    // ── Read the body per framing ──
    const auto framing = body_framing(headers, request.method);
    std::expected<std::string, Error> body = std::string{};
    std::multimap<std::string, std::string> trailers;
    switch (framing) {
        case BodyFraming::ABSENT:
            body = std::string{};
            break;
        case BodyFraming::ZERO_LENGTH: {
            auto chunked = co_await read_zero_length_body(stream, window, headers, limits, context);
            if (!chunked) {
                co_return std::unexpected(std::move(chunked.error()));
            }
            trailers = std::move(chunked->trailers);
            body = std::string{};
            break;
        }
        case BodyFraming::FIXED:
            body = co_await read_fixed_body(stream, window, headers.content_length, context);
            break;
        case BodyFraming::CHUNKED: {
            auto chunked = co_await read_chunked_body(stream, window, limits, context);
            if (!chunked) {
                co_return std::unexpected(std::move(chunked.error()));
            }
            body = std::move(chunked->body);
            trailers = std::move(chunked->trailers);
            break;
        }
        case BodyFraming::UNTIL_EOF:
            body = co_await read_until_eof(stream, window, limits, context);
            break;
    }
    if (!body) {
        co_return std::unexpected(std::move(body.error()));
    }

    // Leftover bytes belong to the next response on a keep-alive connection.
    pending = window.take_rest();

    SPDLOG_TRACE("{} \"{}\" -> {} ({} bytes)", method_name(request.method), redacted_url(request.target),
                 headers.status, body->size());

    co_return RawResponse{
        .status = headers.status,
        .framing =
            {
                .version = headers.minor_version == 0 ? HttpVersion::V1_0 : HttpVersion::V1_1,
                .self_delimiting = framing != BodyFraming::UNTIL_EOF,
                .connection_close = headers.connection_close,
                .keep_alive = headers.connection_keep_alive,
                .max = headers.keep_alive_max,
                .timeout = headers.keep_alive_timeout,
            },
        .headers = std::move(headers.headers),
        .trailers = std::move(trailers),
        .body = std::move(*body),
    };
}

coro::Task<std::expected<RawResponse, Error>> exchange(net::Stream& stream, const WireRequest& request,
                                                       const Limits& limits) {
    std::string pending;
    co_return co_await exchange(stream, request, limits, pending);
}

}  // namespace http::protocol
