//
// http — full HTTP/1.x request-response exchange over a net::Stream.
//

#include "exchange.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <spdlog/spdlog.h>

#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/chunked.h"
#include "infrastructure/http/protocol/read_window.hpp"
#include "infrastructure/http/protocol/response_headers.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/transport/stream.h"
#include "support/fmt.hpp"
#include "support/redact.hpp"

namespace http::protocol {
namespace {

constexpr std::size_t READ_CHUNK = 4096;

[[nodiscard]] std::string stage_context(const WireRequest& request) {
    return fmt::format("{} {}", method_name(request.method), support::redacted_url(request.target));
}

[[nodiscard]] coro::Task<std::expected<std::string, Error>> read_fixed_body(net::Stream& stream, ReadWindow& window,
                                                                            const std::size_t total,
                                                                            const WireRequest& request) {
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
            co_return std::unexpected(connection_error(stage_context(request)));
        }
        assert(*read > 0);
        if (*read == 0) {
            co_return std::unexpected(connection_error(stage_context(request)));
        }
        body.append(reinterpret_cast<const char*>(buffer.data()), *read);
    }
    co_return body;
}

[[nodiscard]] coro::Task<std::expected<std::string, Error>> read_until_eof(net::Stream& stream, ReadWindow& window,
                                                                           const Limits& limits,
                                                                           const WireRequest& request) {
    std::string body = window.take_rest();

    for (;;) {
        if (body.size() > limits.max_body_bytes) {
            co_return std::unexpected(Error{ErrorCode::BODY_TOO_LARGE, "response body exceeds limit"});
        }
        std::array<std::uint8_t, READ_CHUNK> buffer{};
        // Read at most 1 byte beyond max_body_bytes so exact-limit responses
        // reach EOF without over-reading up to a full READ_CHUNK past the cap.
        const auto remaining = limits.max_body_bytes - body.size();
        const auto max_read = std::min<std::size_t>(READ_CHUNK, remaining < READ_CHUNK ? remaining + 1 : READ_CHUNK);
        auto read = co_await stream.read_some(std::span(buffer.data(), max_read));
        if (!read) {
            if (read.error() == net::IoError::END_OF_STREAM) {
                co_return body;
            }
            co_return std::unexpected(connection_error(stage_context(request)));
        }
        assert(*read > 0);
        if (*read == 0) {
            co_return std::unexpected(connection_error(stage_context(request)));
        }
        body.append(reinterpret_cast<const char*>(buffer.data()), *read);
    }
}

[[nodiscard]] coro::Task<std::expected<ChunkedBody, Error>> read_zero_length_body(net::Stream& stream,
                                                                                  ReadWindow& window,
                                                                                  const HeaderOutcome& headers,
                                                                                  const Limits& limits,
                                                                                  const WireRequest& request) {
    if (headers.has_content_length && headers.content_length != 0) {
        co_return std::unexpected(Error{ErrorCode::RESPONSE_PARSE_FAILED, "205 response has a non-empty body"});
    }
    if (headers.is_chunked) {
        const std::string context = stage_context(request);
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
        auto body = co_await read_until_eof(stream, window, limits, request);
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
    const auto wire = serialize(request);
    const auto* wire_bytes = reinterpret_cast<const std::uint8_t*>(wire.data());
    if (auto sent = co_await stream.send_all(std::span(wire_bytes, wire.size())); !sent) {
        co_return std::unexpected(connection_error(stage_context(request)));
    }

    ReadWindow window{std::exchange(pending, {})};

    HeaderOutcome headers;
    std::size_t interim_responses = 0;
    bool headers_ready = false;
    while (!headers_ready) {
        headers = parse_headers(window.view(), limits);
        switch (headers.parse_status) {
            case HeaderParseStatus::OK:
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
                    co_return std::unexpected(connection_error(stage_context(request)));
                }
                assert(*read > 0);
                if (*read == 0) {
                    co_return std::unexpected(connection_error(stage_context(request)));
                }
                window.append(reinterpret_cast<const char*>(read_buffer.data()), *read);
                break;
            }
        }
    }

    window.consume(headers.header_end);

    if (headers.status == 101) {
        co_return std::unexpected(Error{ErrorCode::UNSUPPORTED_PROTOCOL, "HTTP protocol upgrade is not supported"});
    }

    const auto framing = body_framing(headers, request.method);
    std::expected<std::string, Error> body = std::string{};
    std::multimap<std::string, std::string> trailers;
    switch (framing) {
        case BodyFraming::ABSENT:
            body = std::string{};
            break;
        case BodyFraming::ZERO_LENGTH: {
            auto chunked = co_await read_zero_length_body(stream, window, headers, limits, request);
            if (!chunked) {
                co_return std::unexpected(std::move(chunked.error()));
            }
            trailers = std::move(chunked->trailers);
            body = std::string{};
            break;
        }
        case BodyFraming::FIXED:
            body = co_await read_fixed_body(stream, window, headers.content_length, request);
            break;
        case BodyFraming::CHUNKED: {
            const std::string context = stage_context(request);
            auto chunked = co_await read_chunked_body(stream, window, limits, context);
            if (!chunked) {
                co_return std::unexpected(std::move(chunked.error()));
            }
            body = std::move(chunked->body);
            trailers = std::move(chunked->trailers);
            break;
        }
        case BodyFraming::UNTIL_EOF:
            body = co_await read_until_eof(stream, window, limits, request);
            break;
    }
    if (!body) {
        co_return std::unexpected(std::move(body.error()));
    }

    pending = window.take_rest();

    if (logging::level_enabled(spdlog::level::trace)) {
        SPDLOG_TRACE("{} \"{}\" -> {} ({} bytes)", method_name(request.method), support::redacted_url(request.target),
                     headers.status, body->size());
    }

    const bool zero_length_eof =
        framing == BodyFraming::ZERO_LENGTH && !headers.has_content_length && !headers.is_chunked;

    co_return RawResponse{
        .status = headers.status,
        .framing =
            {
                .version = headers.minor_version == 0 ? HttpVersion::V1_0 : HttpVersion::V1_1,
                .self_delimiting = framing != BodyFraming::UNTIL_EOF && !zero_length_eof,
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
