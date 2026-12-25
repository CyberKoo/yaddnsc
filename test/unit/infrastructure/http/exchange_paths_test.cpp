//
// Unit tests for the wire serializer and the failure paths of the HTTP exchange
// (src/infrastructure/http/protocol/wire.cpp and exchange.cpp).
//
// Everything runs against a scripted in-memory stream (the net::Stream
// injection point): the response-header parser's smuggling defences, the
// connection framing facts it reports, the strict RFC 9112 chunk-size / trailer
// grammar, and the close-delimited body.
//
// The request guard that refuses an unsafe request lives with the request
// builder (wire_request_test.cpp); this layer serializes a wire request that
// already passed it.
//
// The happy paths (framing, 1xx, keep-alive carry-over, the read window and the
// redirect policy) live in http_coro_test.cpp.
//
// NOTE: ASSERT_* macros expand to `return;`, which is ill-formed inside a
// coroutine body; the coroutine in run_exchange() is therefore assertion-free.
//

#include <algorithm>
#include <coroutine>
#include <cstdint>
#include <cstring>
#include <expected>
#include <initializer_list>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "coro/coro.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/exchange.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/stream.h"

namespace {

using http::Error;
using http::ErrorCode;

/// A chunked response whose chunk-size line is `size_line`, carrying the chunk "hello".
[[nodiscard]] std::string chunked(const std::string_view size_line) {
    return "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + std::string(size_line) + "\r\nhello\r\n0\r\n\r\n";
}

/// A chunked response that ends at once, with `trailers` as its whole trailer section.
[[nodiscard]] std::string chunked_trailed(const std::string_view trailers) {
    return "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n" + std::string(trailers);
}

/// A chunked response with one byte of body and a SIZE_LINE of exactly
/// `metadata_size` bytes including its terminating CRLF.
[[nodiscard]] std::string chunked_with_metadata_size(const std::size_t metadata_size) {
    return "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + std::string("1;x=") +
           std::string(metadata_size - 6, 'a') + "\r\nZ\r\n0\r\n\r\n";
}

/// A scripted in-memory stream: serves the canned response in `chunk`-sized
/// reads and records everything written to it.
class ScriptedStream : public net::Stream {
public:
    explicit ScriptedStream(std::string incoming, const std::size_t chunk = 4096,
                            std::optional<net::IoError> terminal_error = std::nullopt)
        : incoming_(std::move(incoming)), chunk_(chunk), terminal_error_(terminal_error) {}

    [[nodiscard]] coro::Task<std::expected<void, net::IoError>> ensure_connected() override { co_return {}; }

    [[nodiscard]] coro::Task<std::expected<std::size_t, net::IoError>> read_some(
        const std::span<std::uint8_t> buf) override {
        if (buf.empty()) {
            co_return 0;
        }
        if (cursor_ >= incoming_.size()) {
            if (terminal_error_) {
                co_return std::unexpected(*terminal_error_);
            }
            co_return std::unexpected(net::IoError::END_OF_STREAM);
        }
        const std::size_t available = incoming_.size() - cursor_;
        const std::size_t count = std::min({buf.size(), chunk_, available});
        std::memcpy(buf.data(), incoming_.data() + cursor_, count);
        cursor_ += count;
        co_return count;
    }

    [[nodiscard]] coro::Task<std::expected<void, net::IoError>> read_exact(const std::span<std::uint8_t> buf) override {
        std::size_t filled = 0;
        while (filled < buf.size()) {
            auto read = co_await read_some(buf.subspan(filled));
            if (!read) {
                co_return std::unexpected(read.error());
            }
            if (*read == 0) {
                co_return std::unexpected(net::IoError::END_OF_STREAM);
            }
            filled += *read;
        }
        co_return {};
    }

    [[nodiscard]] coro::Task<std::expected<void, net::IoError>> send_all(
        const std::span<const std::uint8_t> data) override {
        sent_.append(reinterpret_cast<const char*>(data.data()), data.size());
        co_return {};
    }

    void close() noexcept override {}

    [[nodiscard]] bool connected() const noexcept override { return true; }

    [[nodiscard]] const std::string& sent() const noexcept { return sent_; }

private:
    std::string incoming_;
    std::size_t chunk_;
    std::size_t cursor_{0};
    std::optional<net::IoError> terminal_error_;
    std::string sent_;
};

/// Run one exchange against a scripted stream.
[[nodiscard]] std::expected<http::protocol::RawResponse, Error> run_exchange(const std::string_view response_wire,
                                                                             const http::protocol::WireRequest& request,
                                                                             const http::Limits& limits = {}) {
    ScriptedStream stream{std::string(response_wire)};
    std::string pending;
    return coro::run([&]() -> coro::Task<std::expected<http::protocol::RawResponse, Error>> {
        co_return co_await http::protocol::exchange(stream, request, limits, pending);
    }());
}

[[nodiscard]] http::protocol::WireRequest get_to(std::string target = "/dns-query") {
    http::protocol::WireRequest request;
    request.method = http::Method::GET;
    request.target = std::move(target);
    request.headers.emplace("Host", "example.test");
    return request;
}

/// Expect the response parser to reject `response_wire` with `code` and `message`.
void expect_response_rejected(const std::string_view response_wire, const ErrorCode code,
                              const std::string_view message, const http::Limits& limits = {}) {
    const auto response = run_exchange(response_wire, get_to(), limits);
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, code);
    EXPECT_EQ(response.error().message, message);
}

// ---------------------------------------------------------------------------
// wire serialization
// ---------------------------------------------------------------------------

TEST(HttpWireSerialize, methodNamesMatchTheRequestLine) {
    EXPECT_EQ(http::protocol::method_name(http::Method::GET), "GET");
    EXPECT_EQ(http::protocol::method_name(http::Method::POST), "POST");
    EXPECT_EQ(http::protocol::method_name(http::Method::PUT), "PUT");
    EXPECT_EQ(http::protocol::method_name(http::Method::DELETE), "DELETE");
    EXPECT_EQ(http::protocol::method_name(http::Method::PATCH), "PATCH");
    EXPECT_EQ(http::protocol::method_name(http::Method::HEAD), "HEAD");
    EXPECT_EQ(http::protocol::method_name(http::Method::OPTIONS), "OPTIONS");
}

TEST(HttpWireSerialize, emptyTargetFallsBackToTheRootPath) {
    http::protocol::WireRequest request;
    request.method = http::Method::HEAD;
    request.version = http::HttpVersion::V1_0;
    request.headers.emplace("Connection", "close");

    EXPECT_EQ(http::protocol::serialize(request), "HEAD / HTTP/1.0\r\nConnection: close\r\n\r\n");
}

TEST(HttpWireSerialize, bodyFollowsTheTerminatedHeaderBlock) {
    http::protocol::WireRequest request;
    request.method = http::Method::POST;
    request.target = "/dns-query";
    request.headers.emplace("Content-Length", "7");
    request.body = "payload";

    EXPECT_EQ(http::protocol::serialize(request), "POST /dns-query HTTP/1.1\r\nContent-Length: 7\r\n\r\npayload");
}

// ---------------------------------------------------------------------------
// response header parser: the smuggling defences
// ---------------------------------------------------------------------------

TEST(HttpExchangeResponseHeader, malformedStatusLineIsRejected) {
    expect_response_rejected("NOT HTTP AT ALL\r\n\r\n", ErrorCode::RESPONSE_PARSE_FAILED, "malformed response headers");
}

TEST(HttpExchangeResponseHeader, unknownMinorVersionIsRejected) {
    for (const auto& version : {"HTTP/1.2 200 OK\r\n\r\n", "HTTP/1.9 200 OK\r\n\r\n"}) {
        SCOPED_TRACE(version);
        expect_response_rejected(version, ErrorCode::RESPONSE_PARSE_FAILED, "unsupported HTTP version");
    }
}

TEST(HttpExchangeResponseHeader, contentLengthMustBeNumeric) {
    expect_response_rejected("HTTP/1.1 200 OK\r\nContent-Length: 12x\r\n\r\n", ErrorCode::RESPONSE_PARSE_FAILED,
                             "invalid Content-Length header");
}

TEST(HttpExchangeResponseHeader, conflictingDuplicateContentLengthIsRejected) {
    // Two Content-Length fields that disagree are the classic desync vector.
    expect_response_rejected("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 3\r\n\r\nab",
                             ErrorCode::RESPONSE_PARSE_FAILED, "conflicting Content-Length headers");
}

TEST(HttpExchangeResponseHeader, contentLengthOverTheLimitIsRejected) {
    http::Limits limits;
    limits.max_body_bytes = 2;
    expect_response_rejected("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", ErrorCode::BODY_TOO_LARGE,
                             "Content-Length exceeds limit", limits);
}

TEST(HttpExchangeResponseHeader, connectionMustBeATokenList) {
    // A trailing comma leaves an empty element, so the list is not well formed.
    for (const auto& value : {"close,", "clo se"}) {
        SCOPED_TRACE(value);
        const std::string wire =
            std::string("HTTP/1.1 200 OK\r\nConnection: ") + value + "\r\nContent-Length: 0\r\n\r\n";
        expect_response_rejected(wire, ErrorCode::RESPONSE_PARSE_FAILED, "invalid Connection header");
    }
}

TEST(HttpExchangeResponseHeader, connectionMustNotNameCloseAndKeepAliveTogether) {
    expect_response_rejected("HTTP/1.1 200 OK\r\nConnection: close, keep-alive\r\nContent-Length: 0\r\n\r\n",
                             ErrorCode::RESPONSE_PARSE_FAILED, "conflicting Connection directives");
}

TEST(HttpExchangeResponseHeader, onlyTheChunkedTransferCodingIsAccepted) {
    // Accepting `gzip, chunked` without decoding gzip would corrupt the
    // representation, so any coding other than a bare `chunked` is refused.
    expect_response_rejected("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", ErrorCode::RESPONSE_PARSE_FAILED,
                             "unsupported Transfer-Encoding");
    expect_response_rejected(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
        ErrorCode::RESPONSE_PARSE_FAILED, "multiple Transfer-Encoding headers");
}

TEST(HttpExchangeResponseHeader, http10CannotUseChunkedEncoding) {
    // HTTP/1.0 has no chunked coding, so a peer claiming both is lying or broken.
    expect_response_rejected("HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
                             ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/1.0 response uses chunked encoding");
}

TEST(HttpExchangeResponseHeader, keepAliveParametersAreCarried) {
    const auto response =
        run_exchange("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nKeep-Alive: max=42, timeout=7\r\n\r\n", get_to());

    ASSERT_TRUE(response.has_value());
    ASSERT_TRUE(response->framing.max.has_value());
    ASSERT_TRUE(response->framing.timeout.has_value());
    EXPECT_EQ(*response->framing.max, 42U);
    EXPECT_EQ(*response->framing.timeout, 7U);
    EXPECT_TRUE(response->framing.self_delimiting);
}

TEST(HttpExchangeResponseFraming, connectionCloseIsReportedAsAFactNotADecision) {
    // Whether this connection is reused is the session's decision; the parser
    // only reports what the peer said.
    const auto response = run_exchange("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", get_to());

    ASSERT_TRUE(response.has_value());
    EXPECT_TRUE(response->framing.connection_close);
    EXPECT_TRUE(response->framing.self_delimiting);
    EXPECT_EQ(response->framing.version, http::HttpVersion::V1_1);
}

TEST(HttpExchangeResponseFraming, http10NeedsAnExplicitKeepAlive) {
    const auto plain = run_exchange("HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n", get_to());
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(plain->framing.version, http::HttpVersion::V1_0);
    EXPECT_FALSE(plain->framing.keep_alive);

    const auto kept = run_exchange("HTTP/1.0 200 OK\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n", get_to());
    ASSERT_TRUE(kept.has_value());
    EXPECT_TRUE(kept->framing.keep_alive);
}

TEST(HttpExchangeResponseBody, closeDelimitedRunsToThePeerClose) {
    // Neither Content-Length nor chunked: the body ends where the peer stops
    // writing, and such a connection cannot be reused.
    const auto response = run_exchange("HTTP/1.1 200 OK\r\n\r\nclose delimited", get_to());

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->text(), "close delimited");
    EXPECT_FALSE(response->framing.self_delimiting);
}

TEST(HttpExchangeResponseBody, socketFailureAfterPartialCloseDelimitedBodyReturnsConnectionLost) {
    ScriptedStream stream{"HTTP/1.1 200 OK\r\n\r\npartial", 4096, net::IoError::CONNECTION_FAILED};
    std::string pending;
    const auto response = coro::run([&]() -> coro::Task<std::expected<http::protocol::RawResponse, Error>> {
        co_return co_await http::protocol::exchange(stream, get_to(), {}, pending);
    }());

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::CONNECTION_LOST);
}

TEST(HttpExchangeResponseBody, prematureEofBeforeChunkTerminatorReturnsConnectionLost) {
    const auto response = run_exchange("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n", get_to());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::CONNECTION_LOST);
}

TEST(HttpExchangeResponseBody, oneShotOverloadCarriesNothingForward) {
    // The overload without a `pending` is for callers that own the whole
    // connection, so it runs the same exchange and keeps nothing afterwards.
    ScriptedStream stream{"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokleftover"};
    const auto response = coro::run(http::protocol::exchange(stream, get_to(), http::Limits{}));

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->text(), "ok");
    EXPECT_TRUE(response->framing.self_delimiting);
}

// ---------------------------------------------------------------------------
// 205 Reset Content: the framing must declare a zero-length body, and the
// framing it used is consumed so the stream stays aligned
// ---------------------------------------------------------------------------

TEST(HttpExchangeResetContent, contentLengthZeroIsAccepted) {
    const auto response = run_exchange("HTTP/1.1 205 Reset Content\r\nContent-Length: 0\r\n\r\n", get_to());

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 205);
    EXPECT_TRUE(response->text().empty());
    EXPECT_TRUE(response->framing.self_delimiting);
}

TEST(HttpExchangeResetContent, emptyChunkedBodyIsAccepted) {
    const auto response =
        run_exchange("HTTP/1.1 205 Reset Content\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", get_to());

    ASSERT_TRUE(response.has_value());
    EXPECT_TRUE(response->text().empty());
    EXPECT_TRUE(response->framing.self_delimiting);
}

TEST(HttpExchangeResetContent, closeDelimitedEmptyBodyIsAccepted) {
    const auto response = run_exchange("HTTP/1.1 205 Reset Content\r\nConnection: close\r\n\r\n", get_to());

    ASSERT_TRUE(response.has_value());
    EXPECT_TRUE(response->text().empty());
    EXPECT_TRUE(response->framing.connection_close);
    EXPECT_FALSE(response->framing.self_delimiting);
}

TEST(HttpExchangeResetContent, closeDelimitedTransportFailureReturnsConnectionLost) {
    ScriptedStream stream{"HTTP/1.1 205 Reset Content\r\nConnection: close\r\n\r\n", 4096,
                          net::IoError::CONNECTION_FAILED};
    std::string pending;
    const auto response = coro::run([&]() -> coro::Task<std::expected<http::protocol::RawResponse, Error>> {
        co_return co_await http::protocol::exchange(stream, get_to(), {}, pending);
    }());

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::CONNECTION_LOST);
}

TEST(HttpExchangeResetContent, nonEmptyBodyIsRejected) {
    // Whatever framing a 205 announces, it must not carry a single byte.
    expect_response_rejected("HTTP/1.1 205 Reset Content\r\nContent-Length: 3\r\n\r\nabc",
                             ErrorCode::RESPONSE_PARSE_FAILED, "205 response has a non-empty body");
    expect_response_rejected("HTTP/1.1 205 Reset Content\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
                             ErrorCode::RESPONSE_PARSE_FAILED, "205 response has a non-empty body");
    expect_response_rejected("HTTP/1.1 205 Reset Content\r\nConnection: close\r\n\r\nx",
                             ErrorCode::RESPONSE_PARSE_FAILED, "205 response has a non-empty body");
}

TEST(HttpExchangeResetContent, missingFramingIsRejected) {
    // Without a length, chunked coding, or a close, there is no boundary that
    // could prove the body is empty.
    expect_response_rejected("HTTP/1.1 205 Reset Content\r\n\r\n", ErrorCode::RESPONSE_PARSE_FAILED,
                             "205 response lacks zero-length framing");
}

// ---------------------------------------------------------------------------
// chunk coding: the RFC 9112 size line
// ---------------------------------------------------------------------------

TEST(HttpExchangeChunkCoding, sizeLineAtTheMetadataLimitIsAccepted) {
    constexpr std::string_view prefix = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    http::Limits limits;
    limits.max_header_bytes = prefix.size();

    const auto response = run_exchange(chunked_with_metadata_size(limits.max_header_bytes), get_to(), limits);

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->body, "Z");
}

TEST(HttpExchangeChunkCoding, sizeLineOverTheMetadataLimitIsRejectedWhenAlreadyBuffered) {
    constexpr std::string_view prefix = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    http::Limits limits;
    limits.max_header_bytes = prefix.size();

    const auto response = run_exchange(chunked_with_metadata_size(limits.max_header_bytes + 1), get_to(), limits);

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::HEADERS_TOO_LARGE);
    EXPECT_EQ(response.error().message, "chunk metadata exceeds limit");
}

TEST(HttpExchangeChunkCoding, sizeLineOverTheMetadataLimitIsRejectedOnTheFinalRead) {
    constexpr std::string_view prefix = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    http::Limits limits;
    limits.max_header_bytes = prefix.size();
    ScriptedStream stream{chunked_with_metadata_size(limits.max_header_bytes + 1), limits.max_header_bytes - 1};
    std::string pending;

    const auto response = coro::run([&]() -> coro::Task<std::expected<http::protocol::RawResponse, Error>> {
        co_return co_await http::protocol::exchange(stream, get_to(), limits, pending);
    }());

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::HEADERS_TOO_LARGE);
    EXPECT_EQ(response.error().message, "chunk metadata exceeds limit");
}

TEST(HttpExchangeChunkCoding, sizeLineAcceptsWellFormedExtensions) {
    for (const auto& size_line :
         {"5", "5;ext", "5;a;b=c", "5;ext=value", "5;ext=\"v\"", R"(5;e="a\"b")", "5;ext=\"v\";other=1"}) {
        SCOPED_TRACE(size_line);
        const auto response = run_exchange(chunked(size_line), get_to());
        ASSERT_TRUE(response.has_value());
        EXPECT_EQ(response->text(), "hello");
    }
}

TEST(HttpExchangeChunkCoding, sizeLineRejectsMalformedExtensions) {
    for (const auto& size_line : {
             "5;=v",       // empty extension name
             "5;a b",      // name not followed by a value
             "5;a=",       // value missing entirely
             "5;a=,b",     // value starts with a non-token byte
             "5;e=\"a\\",  // escape character at the end of the quoted string
             "5;e=\"abc",  // quoted string never closed
             "5;e=\"a\"x"  // trailing byte after the quoted value
         }) {
        SCOPED_TRACE(size_line);
        expect_response_rejected(chunked(size_line), ErrorCode::RESPONSE_PARSE_FAILED,
                                 "malformed chunk size or extension");
    }
}

TEST(HttpExchangeChunkCoding, sizeLineRejectsControlCharactersInsideQuotedValues) {
    expect_response_rejected(chunked("5;e=\"a\x01\""), ErrorCode::RESPONSE_PARSE_FAILED,
                             "malformed chunk size or extension");
}

TEST(HttpExchangeChunkCoding, sizeLineMustCarryAHexSize) {
    expect_response_rejected(chunked(""), ErrorCode::RESPONSE_PARSE_FAILED, "malformed chunk size or extension");
    expect_response_rejected(chunked("zz"), ErrorCode::RESPONSE_PARSE_FAILED, "invalid chunk size");
}

TEST(HttpExchangeChunkCoding, delimiterMustBeCrLf) {
    // A bare LF in the size line is a smuggling trick: a proxy and an origin that
    // disagree about where the line ends see two different messages.
    expect_response_rejected("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\nhello",
                             ErrorCode::RESPONSE_PARSE_FAILED, "malformed chunk delimiter");
}

TEST(HttpExchangeChunkCoding, trailerSectionMustParse) {
    for (const auto& trailers : {"X T: 1\r\n\r\n", "X-T\r\n\r\n"}) {
        SCOPED_TRACE(trailers);
        expect_response_rejected(chunked_trailed(trailers), ErrorCode::RESPONSE_PARSE_FAILED,
                                 "malformed chunked trailers");
    }
}

TEST(HttpExchangeChunkCoding, trailerSectionForbidsFramingAndRoutingFields) {
    // A trailer that re-states framing or routing is how a second reading of the
    // message gets smuggled past a proxy.
    for (const auto& trailers : {"Host: other.test\r\n\r\n", "Content-Length: 5\r\n\r\n",
                                 "Transfer-Encoding: chunked\r\n\r\n", "Connection: close\r\n\r\n"}) {
        SCOPED_TRACE(trailers);
        expect_response_rejected(chunked_trailed(trailers), ErrorCode::RESPONSE_PARSE_FAILED,
                                 "malformed, forbidden, or unsafe chunked trailer");
    }
}

}  // namespace
