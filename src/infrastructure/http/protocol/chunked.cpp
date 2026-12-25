//
// http — RFC 9112 §7.1 chunked transfer-coding implementation.
//

#include "chunked.h"

#include <array>
#include <cassert>
#include <charconv>
#include <cstdint>
#include <system_error>
#include <utility>

#include "infrastructure/http/protocol/field_chars.hpp"
#include "infrastructure/http/protocol/read_window.hpp"
#include "infrastructure/http/protocol/response_headers.h"
#include "infrastructure/network/transport/stream.h"

namespace http::protocol {
namespace {

constexpr std::size_t READ_CHUNK = 4096;

[[nodiscard]] coro::Task<std::expected<void, Error>> read_more(net::Stream& stream, ReadWindow& window,
                                                               const std::string_view context) {
    std::array<std::uint8_t, READ_CHUNK> buffer{};
    auto read = co_await stream.read_some(buffer);
    if (!read) {
        co_return std::unexpected(connection_error(context));
    }
    assert(*read > 0);
    if (*read == 0) {
        co_return std::unexpected(connection_error(context));
    }
    window.append(reinterpret_cast<const char*>(buffer.data()), *read);
    co_return {};
}

}  // namespace

bool valid_chunk_extensions(const std::string_view extensions) noexcept {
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

std::expected<std::size_t, Error> parse_chunk_size(const std::string_view line) {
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

coro::Task<std::expected<ChunkedBody, Error>> read_chunked_body(net::Stream& stream, ReadWindow& window,
                                                                const Limits& limits, const std::string_view context) {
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
                auto trailers = parse_trailers(window.view().substr(0, trailers_end));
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

}  // namespace http::protocol
