//
// Unit tests for the coroutine HTTP protocol layer, driven by a scripted
// in-memory stream (the net::Stream injection point).
//
// Covers: framing per framing style, 1xx interim handling, the upgrade reject,
// keep-alive carry-over, the lazy chunked read window, the redirect policy,
// transport connection setup and the session close deferral.
//
// NOTE: ASSERT_* macros expand to `return;`, which is ill-formed inside a
// coroutine body; these tests use EXPECT_* only.
//

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <expected>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "coro/coro.h"
#include "domain/error/dns_error.h"
#include "domain/error/dns_error_info.h"
#include "domain/network/address_family.h"
#include "domain/network/inet_address.h"
#include "infrastructure/http/connection_pool.h"
#include "infrastructure/http/detail/redirect.h"
#include "infrastructure/http/detail/transport.h"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/exchange.h"
#include "infrastructure/http/protocol/exchange.h"
#include "infrastructure/http/protocol/read_window.hpp"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/stream.h"
#include "support/uri/uri.h"

namespace {

using http::ErrorCode;
using http::protocol::ReadWindow;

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

[[nodiscard]] http::protocol::WireRequest get_request(std::string target = "/index.html") {
    http::protocol::WireRequest request;
    request.method = http::Method::GET;
    request.target = std::move(target);
    request.headers.emplace("Host", "example.test");
    return request;
}

/// Run one exchange against a scripted stream.
[[nodiscard]] std::expected<http::protocol::RawResponse, http::Error> run_exchange(
    ScriptedStream& stream, const http::protocol::WireRequest& request, std::string& pending,
    const http::Limits& limits = {}) {
    return coro::run([&]() -> coro::Task<std::expected<http::protocol::RawResponse, http::Error>> {
        co_return co_await http::protocol::exchange(stream, request, limits, pending);
    }());
}

TEST(HttpResolveHost, Literal_WithoutResolver_ReturnsAddress) {
    const http::Options options;
    const auto result = coro::run(http::resolve_host("203.0.113.10", options));
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 1U);
    EXPECT_EQ(result->front().to_string(), "203.0.113.10");
}

TEST(HttpResolveHost, Hostname_WithoutResolver_FailsExplicitly) {
    const http::Options options;
    const auto result = coro::run(http::resolve_host("example.test", options));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, ErrorCode::RESOLVE_FAILED);
    EXPECT_EQ(result.error().message, "no hostname resolver configured");
}

TEST(HttpResolveHost, InjectedResolver_ReceivesHostnameAndFamily) {
    http::Options options;
    options.address_family = domain::AddressFamily::IPV6;
    int calls = 0;
    options.resolve = [&calls](std::string host, std::optional<domain::AddressFamily> family)
        -> coro::Task<std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo>> {
        ++calls;
        EXPECT_EQ(host, "example.test");
        EXPECT_EQ(family, domain::AddressFamily::IPV6);
        co_return std::vector<domain::InetAddress>{*domain::InetAddress::parse("2001:db8::10")};
    };
    const auto result = coro::run(http::resolve_host("example.test", options));
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 1U);
    EXPECT_EQ(result->front().to_string(), "2001:db8::10");
    EXPECT_EQ(calls, 1);
    const auto literal = coro::run(http::resolve_host("203.0.113.10", options));
    EXPECT_TRUE(literal.has_value());
    EXPECT_EQ(calls, 1);
}

TEST(HttpResolveHost, ResolverFailure_PreservesDiagnostic) {
    http::Options options;
    options.resolve = [](std::string, std::optional<domain::AddressFamily>)
        -> coro::Task<std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo>> {
        co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::NX_DOMAIN, "injected NXDOMAIN"});
    };
    const auto result = coro::run(http::resolve_host("example.test", options));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, ErrorCode::RESOLVE_FAILED);
    EXPECT_EQ(result.error().message, "injected NXDOMAIN");
}

TEST(HttpResolveHost, ResolverCancellation_Propagates) {
    http::Options options;
    coro::CancelScope* active_scope = nullptr;
    options.resolve = [&active_scope](std::string, std::optional<domain::AddressFamily>)
        -> coro::Task<std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo>> {
        active_scope->cancel();
        co_await coro::checkpoint();
        co_return std::vector<domain::InetAddress>{};
    };
    bool returned = false;
    coro::run([&]() -> coro::Task<void> {
        const auto outcome = co_await coro::with_cancel_scope([&](coro::CancelScope& scope) -> coro::Task<void> {
            active_scope = &scope;
            [[maybe_unused]] const auto result = co_await http::resolve_host("example.test", options);
            returned = true;
        });
        EXPECT_TRUE(outcome.cancelled);
    }());
    EXPECT_FALSE(returned);
}

TEST(HttpWireRequest, ConnectionError_PreservesCodeAndStageMessage) {
    const auto error = http::connection_error("GET /index.html");
    EXPECT_EQ(error.code, ErrorCode::CONNECTION_LOST);
    EXPECT_EQ(error.message, "GET /index.html: connection lost");
}

TEST(HttpWireRequest, ConnectError_PreservesCodeAndMessage) {
    const auto error = http::connect_error("example.test");
    EXPECT_EQ(error.code, ErrorCode::CONNECT_FAILED);
    EXPECT_EQ(error.message, R"(Cannot connect to "example.test")");
}

// ---------------------------------------------------------------------------
// response framing
// ---------------------------------------------------------------------------

TEST(HttpExchange, content_length_body_DecodesAndReadsPastTheBuffer) {
    ScriptedStream stream{"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhelloEXTRA"};
    std::string pending;
    const auto response = run_exchange(stream, get_request(), pending);

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->text(), "hello");
    // Bytes past the body belong to the next response, not to this one.
    EXPECT_EQ(pending, "EXTRA");
    EXPECT_TRUE(stream.sent().starts_with("GET /index.html HTTP/1.1\r\n"));
}

TEST(HttpExchange, chunked_body_WithExtensionsAndTrailers_Decodes) {
    ScriptedStream stream{
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5;ext=\"v\"\r\nhello\r\n"
        "6\r\n world\r\n"
        "0\r\nX-Trailer: yes\r\n\r\n"};
    std::string pending;
    const auto response = run_exchange(stream, get_request(), pending);

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->text(), "hello world");
    ASSERT_EQ(response->trailers.size(), 1U);
    EXPECT_EQ(response->trailers.begin()->first, "X-Trailer");
    EXPECT_EQ(response->trailers.begin()->second, "yes");
    // Chunked coding states its own body boundary, so the connection can carry
    // another request; whether it does is the session's decision.
    EXPECT_TRUE(response->framing.self_delimiting);
}

TEST(HttpExchange, chunked_manyOneByteReads_DecodesIdentically) {
    // 4000 one-byte chunks, each delivered as its own one-byte read, so every
    // incremental branch of the decoder runs and the read window is exercised
    // with the smallest possible steps.
    std::string wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    std::string expected;
    for (int i = 0; i < 4000; ++i) {
        const char digit = static_cast<char>('a' + (i % 26));
        wire += "1\r\n";
        wire += digit;
        wire += "\r\n";
        expected += digit;
    }
    wire += "0\r\n\r\n";

    ScriptedStream stream{std::move(wire), 1};
    std::string pending;
    const auto response = run_exchange(stream, get_request(), pending);

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->size(), expected.size());
    EXPECT_EQ(response->text(), expected);
}

TEST(HttpExchange, interim_100Continue_IsConsumedBeforeTheFinalResponse) {
    ScriptedStream stream{
        "HTTP/1.1 100 Continue\r\n\r\n"
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"};
    std::string pending;
    const auto response = run_exchange(stream, get_request(), pending);

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->text(), "ok");
}

TEST(HttpExchange, upgrade_101_IsRejected) {
    ScriptedStream stream{"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n"};
    std::string pending;
    const auto response = run_exchange(stream, get_request(), pending);

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::UNSUPPORTED_PROTOCOL);
}

TEST(HttpExchange, noBody_204_LeavesTheBodyEmptyAndStaysReusable) {
    ScriptedStream stream{"HTTP/1.1 204 No Content\r\n\r\n"};
    std::string pending;
    const auto response = run_exchange(stream, get_request(), pending);

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 204);
    EXPECT_TRUE(response->text().empty());
    // 204 carries no body at all, so the next response starts right here.
    EXPECT_TRUE(response->framing.self_delimiting);
}

TEST(HttpExchange, keepAlive_twoResponsesInOneRead_CarryOverThroughPending) {
    ScriptedStream stream{
        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\none"
        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\ntwo"};
    std::string pending;

    const auto first = run_exchange(stream, get_request("/first"), pending);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->text(), "one");
    EXPECT_TRUE(pending.starts_with("HTTP/1.1 200 OK"));

    const auto second = run_exchange(stream, get_request("/second"), pending);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->text(), "two");
    EXPECT_TRUE(pending.empty());
    EXPECT_TRUE(second->framing.self_delimiting);
}

TEST(HttpExchange, conflicting_framing_IsRejected) {
    ScriptedStream stream{"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"};
    std::string pending;
    const auto response = run_exchange(stream, get_request(), pending);

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::RESPONSE_PARSE_FAILED);
}

TEST(HttpExchange, headers_overTheLimit_Fail) {
    std::string wire = "HTTP/1.1 200 OK\r\nX-Filler: ";
    wire += std::string(200, 'a');
    wire += "\r\nContent-Length: 0\r\n\r\n";

    ScriptedStream stream{std::move(wire)};
    std::string pending;
    http::Limits limits;
    limits.max_header_bytes = 64;
    const auto response = run_exchange(stream, get_request(), pending, limits);

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::HEADERS_TOO_LARGE);
}

// ---------------------------------------------------------------------------
// the lazy read window
// ---------------------------------------------------------------------------

TEST(ReadWindow, consumingTinyIncrements_KeepsTheLiveBufferBounded) {
    // One byte appended and one byte consumed per step, 100000 times: the live
    // buffer must never grow with the amount consumed, which is what makes the
    // decoder linear instead of quadratic.
    ReadWindow window{"x"};
    std::size_t max_live = 0;
    for (int i = 0; i < 100000; ++i) {
        window.append("y", 1);
        window.consume(1);
        max_live = std::max(max_live, window.capacity_in_use());
    }

    EXPECT_EQ(window.size(), 1U);  // the first byte was never consumed
    EXPECT_GE(window.compacted_bytes(), 100000U - 2 * ReadWindow::COMPACT_THRESHOLD);  // dropped, not copied
    EXPECT_LT(max_live, 2 * ReadWindow::COMPACT_THRESHOLD + 8);
}

TEST(ReadWindow, take_rest_EmptiesTheWindow) {
    ReadWindow window{"abcdef"};
    window.consume(3);
    EXPECT_EQ(window.take_rest(), "def");
    EXPECT_EQ(window.size(), 0U);
    EXPECT_TRUE(window.view().empty());
}

// ---------------------------------------------------------------------------
// redirect policy
// ---------------------------------------------------------------------------

TEST(HttpRedirect, moved_permanently_RewritesToGetAndKeepsTheOrigin) {
    const http::Request current;
    const auto uri = support::Uri::parse("https://example.test/old").value();
    http::Options options;

    const auto evaluation = http::evaluate_redirect(301, {{"Location", "/new?q=1"}}, 0, options, current, uri);

    ASSERT_TRUE(evaluation.plan.has_value());
    EXPECT_FALSE(evaluation.plan->cross_origin);
    EXPECT_EQ(evaluation.plan->next.method, http::Method::GET);
    EXPECT_EQ(evaluation.plan->uri.get_schema(), "https");
    EXPECT_EQ(evaluation.plan->uri.get_host(), "example.test");
    EXPECT_EQ(evaluation.plan->target, "/new?q=1");
    EXPECT_FALSE(evaluation.plan->next.body.has_value());
}

TEST(HttpRedirect, Resolve_RelativeReferences_UsesUriResolution) {
    const http::Request current;
    const auto uri = support::Uri::parse("https://example.test/a//b?q=old").value();
    const http::Options options;
    const std::pair<std::string_view, std::string_view> cases[] = {
        {"next", "/a//next"},
        {"../next", "/a/next"},
        {"/x/.", "/x/"},
        {"/x/..", "/"},
        {"?", "/a//b?"},
        {"#frag", "/a//b?q=old"},
        {"  /new?x=1#frag  ", "/new?x=1"},
        {"//example.test/new", "/new"},
        {"https://example.test/x/../y", "/y"},
    };
    for (const auto& [location, target] : cases) {
        SCOPED_TRACE(location);
        const auto evaluation =
            http::evaluate_redirect(302, {{"Location", std::string(location)}}, 0, options, current, uri);
        ASSERT_TRUE(evaluation.plan.has_value());
        EXPECT_EQ(evaluation.plan->target, target);
        EXPECT_EQ(evaluation.plan->uri.target(), target);
        EXPECT_FALSE(evaluation.plan->cross_origin);
    }
    for (const auto location : {"a b", "//bad:65536", "mailto:user", "ftp://example.test/new"}) {
        SCOPED_TRACE(location);
        EXPECT_FALSE(http::evaluate_redirect(302, {{"Location", location}}, 0, options, current, uri).plan.has_value());
    }
}

TEST(HttpRedirect, temporary_redirect_307_PreservesMethodAndBody) {
    http::Request current;
    current.method = http::Method::POST;
    current.body = "payload";
    current.content_type = "application/dns-message";
    current.replay_safe = true;
    const auto uri = support::Uri::parse("https://example.test/old").value();
    http::Options options;

    const auto evaluation =
        http::evaluate_redirect(307, {{"Location", "https://example.test/new"}}, 0, options, current, uri);

    ASSERT_TRUE(evaluation.plan.has_value());
    ASSERT_TRUE(evaluation.plan->next.body.has_value());
    EXPECT_EQ(*evaluation.plan->next.body, "payload");
    EXPECT_EQ(evaluation.plan->next.method, http::Method::POST);
    EXPECT_EQ(evaluation.plan->next.headers.count("Content-Length"), 0U);
    EXPECT_TRUE(evaluation.plan->next.replay_safe);
    EXPECT_EQ(evaluation.plan->next.content_type, "application/dns-message");
    const auto wire = http::build_wire_request(evaluation.plan->next, "https", "example.test", 443, options);
    ASSERT_EQ(wire.headers.count("Content-Length"), 1U);
    ASSERT_EQ(wire.headers.count("Content-Type"), 1U);
    EXPECT_EQ(wire.headers.find("Content-Length")->second, "7");
    EXPECT_EQ(wire.headers.find("Content-Type")->second, "application/dns-message");
}

TEST(HttpRedirect, cross_origin_307_308_WithBodyIsNotFollowed) {
    http::Request current;
    current.method = http::Method::POST;
    current.body = "payload";
    current.content_type = "application/json";
    const http::Options options;
    const std::pair<std::string_view, std::string_view> cases[] = {
        {"https://example.test/old", "https://other.test/new"},
        {"https://example.test/old", "https://example.test:444/new"},
        {"http://example.test/old", "https://example.test/new"},
    };

    for (const int status : {307, 308}) {
        for (const auto& [current_url, location] : cases) {
            SCOPED_TRACE(status);
            SCOPED_TRACE(location);
            const auto uri = support::Uri::parse(current_url).value();
            auto evaluation =
                http::evaluate_redirect(status, {{"Location", std::string(location)}}, 0, options, current, uri);
            EXPECT_FALSE(evaluation.plan.has_value());
            EXPECT_FALSE(evaluation.limit_reached);

            current.body.reset();
            evaluation =
                http::evaluate_redirect(status, {{"Location", std::string(location)}}, 0, options, current, uri);
            ASSERT_TRUE(evaluation.plan.has_value());
            EXPECT_EQ(evaluation.plan->next.method, http::Method::POST);
            EXPECT_FALSE(evaluation.plan->next.body.has_value());
            current.body = "payload";
        }
    }
}

TEST(HttpRedirect, cross_origin_DropsCredentials) {
    http::Request current;
    current.headers.emplace("Authorization", "Bearer secret");
    current.headers.emplace("Cookie", "session=1");
    current.headers.emplace("X-Keep", "yes");
    const auto uri = support::Uri::parse("https://example.test/old").value();
    http::Options options;

    const auto evaluation =
        http::evaluate_redirect(302, {{"Location", "https://other.test/new"}}, 0, options, current, uri);

    ASSERT_TRUE(evaluation.plan.has_value());
    EXPECT_TRUE(evaluation.plan->cross_origin);
    EXPECT_EQ(evaluation.plan->next.headers.count("Authorization"), 0U);
    EXPECT_EQ(evaluation.plan->next.headers.count("Cookie"), 0U);
    EXPECT_EQ(evaluation.plan->next.headers.count("X-Keep"), 1U);
}

TEST(HttpRedirect, https_to_http_downgrade_IsNotFollowed) {
    const http::Request current;
    const auto uri = support::Uri::parse("https://example.test/old").value();
    http::Options options;

    const auto evaluation =
        http::evaluate_redirect(302, {{"Location", "http://example.test/new"}}, 0, options, current, uri);

    EXPECT_FALSE(evaluation.plan.has_value());
    EXPECT_FALSE(evaluation.limit_reached);
}

TEST(HttpRedirect, beyondTheLimit_ReportsTheLimit) {
    const http::Request current;
    const auto uri = support::Uri::parse("https://example.test/old").value();
    http::Options options;
    options.max_redirects = 2;

    const auto evaluation = http::evaluate_redirect(302, {{"Location", "/new"}}, 2, options, current, uri);

    EXPECT_FALSE(evaluation.plan.has_value());
    EXPECT_TRUE(evaluation.limit_reached);
}

TEST(HttpRedirect, disabledFollowing_LeavesTheResponseAlone) {
    const http::Request current;
    const auto uri = support::Uri::parse("https://example.test/old").value();
    http::Options options;
    options.follow_redirects = false;

    const auto evaluation = http::evaluate_redirect(302, {{"Location", "/new"}}, 0, options, current, uri);

    EXPECT_FALSE(evaluation.plan.has_value());
    EXPECT_FALSE(evaluation.limit_reached);
}

// ---------------------------------------------------------------------------
// connection setup (transport): the TLS identity defaults to the origin host
// ---------------------------------------------------------------------------

/// A factory that records what the transport asked for and serves a scripted
/// stream instead of opening a socket.
class CapturingFactory final : public net::StreamFactory {
public:
    [[nodiscard]] std::unique_ptr<net::Stream> create_tls(domain::InetAddress, std::uint16_t,
                                                          const net::ConnectOptions&,
                                                          const net::TlsOptions& tls_options,
                                                          std::shared_ptr<const net::TlsContext>) override {
        sni = tls_options.sni_hostname;
        ++tls_calls;
        return std::make_unique<ScriptedStream>("HTTP/1.1 204 No Content\r\n\r\n");
    }

    [[nodiscard]] std::unique_ptr<net::Stream> create_tcp(domain::InetAddress, std::uint16_t,
                                                          const net::ConnectOptions&) override {
        ++tcp_calls;
        return std::make_unique<ScriptedStream>("HTTP/1.1 204 No Content\r\n\r\n");
    }

    std::optional<std::string> sni;
    int tls_calls{0};
    int tcp_calls{0};
};

/// Connect through the capturing factory and return the resulting stream.
[[nodiscard]] std::expected<std::unique_ptr<net::Stream>, http::Error> run_connect(const std::string_view scheme,
                                                                                   const std::string_view host,
                                                                                   const domain::InetAddress& address,
                                                                                   const http::Options& options) {
    return coro::run([&]() -> coro::Task<std::expected<std::unique_ptr<net::Stream>, http::Error>> {
        co_return co_await http::connect_stream(scheme, host, std::span(&address, 1), 443, options);
    }());
}

TEST(HttpConnectStream, https_WithoutPinnedName_DefaultsSniToTheOriginHost) {
    auto factory = std::make_shared<CapturingFactory>();
    http::Options options;
    options.factory = factory;
    const auto address = domain::InetAddress::parse("203.0.113.10").value();

    const auto stream = run_connect("https", "example.test", address, options);

    ASSERT_TRUE(stream.has_value());
    EXPECT_EQ(factory->tls_calls, 1);
    ASSERT_TRUE(factory->sni.has_value());
    EXPECT_EQ(*factory->sni, "example.test");
}

TEST(HttpConnectStream, https_WithPinnedName_KeepsTheExplicitSni) {
    auto factory = std::make_shared<CapturingFactory>();
    http::Options options;
    options.factory = factory;
    options.tls.sni_hostname = "pinned.test";
    const auto address = domain::InetAddress::parse("203.0.113.10").value();

    const auto stream = run_connect("https", "example.test", address, options);

    ASSERT_TRUE(stream.has_value());
    ASSERT_TRUE(factory->sni.has_value());
    EXPECT_EQ(*factory->sni, "pinned.test");
}

TEST(HttpConnectStream, https_WithIpLiteralHost_NeverSetsSni) {
    auto factory = std::make_shared<CapturingFactory>();
    http::Options options;
    options.factory = factory;
    const auto address = domain::InetAddress::parse("203.0.113.10").value();

    const auto stream = run_connect("https", "203.0.113.10", address, options);

    ASSERT_TRUE(stream.has_value());
    EXPECT_EQ(factory->tls_calls, 1);
    // RFC 6066 §3 forbids an IP literal in SNI, so nothing is filled in.
    EXPECT_FALSE(factory->sni.has_value());
}

TEST(HttpConnectStream, https_WithIpv6LiteralHost_NeverSetsSni) {
    auto factory = std::make_shared<CapturingFactory>();
    http::Options options;
    options.factory = factory;
    const auto address = domain::InetAddress::parse("2001:db8::10").value();

    const auto stream = run_connect("https", "2001:db8::10", address, options);

    ASSERT_TRUE(stream.has_value());
    EXPECT_EQ(factory->tls_calls, 1);
    EXPECT_FALSE(factory->sni.has_value());
}

TEST(HttpConnectStream, plain_http_OpensTcpAndNeverTouchesTheHostName) {
    auto factory = std::make_shared<CapturingFactory>();
    http::Options options;
    options.factory = factory;
    const auto address = domain::InetAddress::parse("203.0.113.10").value();

    const auto stream = run_connect("http", "example.test", address, options);

    ASSERT_TRUE(stream.has_value());
    EXPECT_EQ(factory->tcp_calls, 1);
    EXPECT_EQ(factory->tls_calls, 0);
    EXPECT_FALSE(factory->sni.has_value());
}

// ---------------------------------------------------------------------------
// session: a close() that lands while another exchange holds the guard
// ---------------------------------------------------------------------------

/// A scripted stream whose connect check parks for one clock tick, so a test
/// can act while an exchange holds the session guard inside ensure_stream().
struct ConnectSignal {
    bool armed{false};
    coro::Notification entered;
};

class SlowConnectStream final : public ScriptedStream {
public:
    explicit SlowConnectStream(std::string incoming, std::shared_ptr<ConnectSignal> signal)
        : ScriptedStream(std::move(incoming)), signal_(std::move(signal)) {}

    [[nodiscard]] coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
        if (signal_->armed) {
            signal_->armed = false;
            signal_->entered.notify();
        }
        co_await coro::sleep_for(std::chrono::milliseconds{1});
        // A resume after a mid-exchange teardown lands here, on the stream the
        // exchange still borrows.
        ++connect_checks;
        co_return {};
    }

    int connect_checks{0};

private:
    std::shared_ptr<ConnectSignal> signal_;
};

/// Serves one queued response payload per TCP connection, on slow-connect
/// streams, and counts the connections.
class ScriptedSessionFactory final : public net::StreamFactory {
public:
    [[nodiscard]] std::unique_ptr<net::Stream> create_tls(domain::InetAddress, std::uint16_t,
                                                          const net::ConnectOptions&, const net::TlsOptions&,
                                                          std::shared_ptr<const net::TlsContext>) override {
        ++tls_calls;
        return std::make_unique<SlowConnectStream>("", signal);
    }

    [[nodiscard]] std::unique_ptr<net::Stream> create_tcp(domain::InetAddress, std::uint16_t,
                                                          const net::ConnectOptions&) override {
        ++tcp_calls;
        std::string payload;
        if (!payloads.empty()) {
            payload = std::move(payloads.front());
            payloads.pop_front();
        }
        return std::make_unique<SlowConnectStream>(std::move(payload), signal);
    }

    std::deque<std::string> payloads;
    std::shared_ptr<ConnectSignal> signal = std::make_shared<ConnectSignal>();
    int tls_calls{0};
    int tcp_calls{0};
};

TEST(HttpRedirect, OneShotAndPooledKeepTheExchangeBudget) {
    for (const bool pooled : {false, true}) {
        auto factory = std::make_shared<ScriptedSessionFactory>();
        factory->payloads = {
            "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.2/next\r\nContent-Length: 0\r\n\r\n",
            "HTTP/1.1 302 Found\r\nLocation: /again\r\nContent-Length: 0\r\n\r\n",
            "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n",
        };
        http::Options options;
        options.factory = factory;
        options.max_redirects = 1;
        coro::ManualClock clock;
        coro::Loop loop{clock};
        http::ConnectionPool pool;
        const http::Request request;
        const auto result =
            coro::run(loop, http::exchange("http://127.0.0.1/start", request, options, pooled ? &pool : nullptr));
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code, ErrorCode::REDIRECT_LIMIT_EXCEEDED);
        EXPECT_EQ(factory->tcp_calls, 2);
    }
}

enum class StalledHttpStage { CONNECT, WRITE, HEADERS, BODY };

class StalledHttpStream final : public ScriptedStream {
public:
    StalledHttpStream(StalledHttpStage stage, int& closed, int& destroyed)
        : ScriptedStream(stage == StalledHttpStage::BODY ? "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\na" : ""),
          stage_(stage), closed_(closed), destroyed_(destroyed) {}

    ~StalledHttpStream() override { ++destroyed_; }

    coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
        if (stage_ == StalledHttpStage::CONNECT) {
            co_await coro::sleep_for(std::chrono::hours{1});
        }
        co_return {};
    }

    coro::Task<std::expected<std::size_t, net::IoError>> read_some(std::span<std::uint8_t> buffer) override {
        if (buffer.empty()) {
            co_return 0;
        }
        const auto read = co_await ScriptedStream::read_some(buffer);
        if (!read && read.error() == net::IoError::END_OF_STREAM) {
            co_await coro::sleep_for(std::chrono::hours{1});
        }
        co_return read;
    }

    coro::Task<std::expected<void, net::IoError>> send_all(std::span<const std::uint8_t> data) override {
        if (stage_ == StalledHttpStage::WRITE) {
            co_await coro::sleep_for(std::chrono::hours{1});
        }
        co_return co_await ScriptedStream::send_all(data);
    }

    void close() noexcept override { ++closed_; }

private:
    StalledHttpStage stage_;
    int& closed_;
    int& destroyed_;
};

class StalledHttpFactory final : public net::StreamFactory {
public:
    explicit StalledHttpFactory(StalledHttpStage stage) : stage_(stage) {}

    std::unique_ptr<net::Stream> create_tls(domain::InetAddress, std::uint16_t, const net::ConnectOptions&,
                                            const net::TlsOptions&, std::shared_ptr<const net::TlsContext>) override {
        return std::make_unique<StalledHttpStream>(stage_, closed_, destroyed_);
    }

    std::unique_ptr<net::Stream> create_tcp(domain::InetAddress, std::uint16_t, const net::ConnectOptions&) override {
        return std::make_unique<StalledHttpStream>(stage_, closed_, destroyed_);
    }

    int closed_ = 0;
    int destroyed_ = 0;

private:
    StalledHttpStage stage_;
};

TEST(HttpClientPool, StalledExchange_CallerBudgetReleasesStream) {
    using namespace std::chrono_literals;
    for (const auto stage :
         {StalledHttpStage::CONNECT, StalledHttpStage::WRITE, StalledHttpStage::HEADERS, StalledHttpStage::BODY}) {
        SCOPED_TRACE(static_cast<int>(stage));
        auto factory = std::make_shared<StalledHttpFactory>(stage);
        http::Options options;
        options.factory = factory;
        options.connect_timeout = 10ms;
        http::ConnectionPool pool;
        const http::Request request;
        coro::ManualClock clock;
        coro::Loop loop{clock};
        auto task = [&]() -> coro::Task<void> {
            const auto outcome = co_await coro::with_timeout(
                20ms, [&] { return http::exchange("https://203.0.113.10/", request, options, &pool); });
            if (stage == StalledHttpStage::CONNECT) {
                EXPECT_FALSE(outcome.timed_out);
                EXPECT_TRUE(outcome.has_value());
                if (outcome.has_value()) {
                    EXPECT_FALSE(outcome->has_value());
                    if (!*outcome) {
                        EXPECT_EQ(outcome->error().code, ErrorCode::CONNECT_FAILED);
                    }
                }
            } else {
                EXPECT_TRUE(outcome.timed_out);
                EXPECT_EQ(factory->closed_, 1);
            }
            EXPECT_EQ(factory->destroyed_, 1);
            EXPECT_EQ(pool.idle_connection_count(), 0U);
            EXPECT_EQ(pool.active_connection_count(), 0U);
            http::Request invalid;
            invalid.headers.emplace("Invalid Header", "value");
            const auto next = co_await coro::with_timeout(
                1ms, [&] { return http::exchange("https://203.0.113.10/", invalid, options, &pool); });
            EXPECT_FALSE(next.timed_out);
            if (next.has_value()) {
                EXPECT_FALSE(next->has_value());
                if (!*next) {
                    EXPECT_EQ(next->error().code, ErrorCode::INVALID_REQUEST);
                }
            }
        };
        coro::run(loop, task());
        EXPECT_EQ(clock.now(), coro::TimePoint{stage == StalledHttpStage::CONNECT ? 10ms : 20ms});
    }
}

TEST(HttpClientPool, KeepAliveDeadline_LoopTimeControlsReuse) {
    using namespace std::chrono_literals;
    for (const auto idle : {1999ms, 2000ms, 2001ms, 100000ms}) {
        SCOPED_TRACE(idle.count());
        auto factory = std::make_shared<ScriptedSessionFactory>();
        const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nKeep-Alive: timeout=2\r\n\r\n";
        factory->payloads = {response + response, response};
        http::Options options;
        options.factory = factory;
        http::ConnectionPool pool;
        const http::Request request;
        coro::ManualClock clock;
        coro::Loop loop{clock};
        auto task = [&]() -> coro::Task<void> {
            EXPECT_TRUE(
                (co_await http::exchange("http://203.0.113.10:8080/first", request, options, &pool)).has_value());
            clock.advance(idle);
            EXPECT_TRUE(
                (co_await http::exchange("http://203.0.113.10:8080/second", request, options, &pool)).has_value());
        };
        coro::run(loop, task());
        EXPECT_EQ(factory->tcp_calls, idle < 2s ? 1 : 2);
    }
}

TEST(HttpClientPool, KeepAliveDeadline_AbsentHeaderDoesNotExpireWhenClientIdleTimeoutDisabled) {
    auto factory = std::make_shared<ScriptedSessionFactory>();
    const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    factory->payloads = {response + response};
    http::Options options;
    options.factory = factory;
    http::ConnectionPool pool{http::PoolOptions{.idle_timeout = std::chrono::seconds{0}}};
    const http::Request request;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    auto task = [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await http::exchange("http://203.0.113.10:8080/first", request, options, &pool)).has_value());
        clock.advance(std::chrono::hours{1});
        EXPECT_TRUE((co_await http::exchange("http://203.0.113.10:8080/second", request, options, &pool)).has_value());
    };
    coro::run(loop, task());
    EXPECT_EQ(factory->tcp_calls, 1);
}

TEST(HttpClientPool, Close_ClearsThePreviousKeepAliveDeadline) {
    auto factory = std::make_shared<ScriptedSessionFactory>();
    const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    factory->payloads = {"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nKeep-Alive: timeout=2\r\n\r\n", response + response};
    http::Options options;
    options.factory = factory;
    http::ConnectionPool pool{http::PoolOptions{.idle_timeout = std::chrono::seconds{0}}};
    const http::Request request;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    auto task = [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await http::exchange("http://203.0.113.10:8080/first", request, options, &pool)).has_value());
        pool.close();
        EXPECT_TRUE((co_await http::exchange("http://203.0.113.10:8080/second", request, options, &pool)).has_value());
        clock.advance(std::chrono::hours{1});
        EXPECT_TRUE((co_await http::exchange("http://203.0.113.10:8080/third", request, options, &pool)).has_value());
    };
    coro::run(loop, task());
    EXPECT_EQ(factory->tcp_calls, 2);
}

// Regression test for mid-exchange close(): a close() landing while a reused
// connection is in flight must not tear down the stream that exchange borrowed;
// teardown is deferred until the exchange finishes, and the next exchange opens
// a fresh connection.
TEST(HttpClientPool, close_DuringActiveExchange_DefersTeardownUntilCompletion) {
    auto factory = std::make_shared<ScriptedSessionFactory>();
    factory->payloads = {
        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\none"
        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\ntwo",
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nthree"};
    http::Options options;
    options.factory = factory;
    http::ConnectionPool pool;
    const http::Request request;

    std::optional<http::Response> first_response;
    std::optional<http::Response> second_response;
    std::optional<http::Response> third_response;
    int calls_before_third = 0;
    coro::ManualClock clock;
    coro::Loop loop{clock};

    auto task = [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            auto first_result = co_await http::exchange("http://203.0.113.10:8080/first", request, options, &pool);
            if (first_result.has_value()) {
                first_response.emplace(std::move(*first_result));
            }
            // Launch a second exchange that reuses connection 1 and parks inside
            // ensure_connected() for 1ms; close() lands mid-exchange.
            factory->signal->armed = true;
            auto second = group.spawn(http::exchange("http://203.0.113.10:8080/second", request, options, &pool));
            co_await factory->signal->entered.wait();
            pool.close();
            auto second_result = co_await second;
            calls_before_third = factory->tcp_calls;
            if (second_result.has_value()) {
                second_response.emplace(std::move(*second_result));
            }
            auto third_result = co_await http::exchange("http://203.0.113.10:8080/third", request, options, &pool);
            if (third_result.has_value()) {
                third_response.emplace(std::move(*third_result));
            }
            co_return;
        });
        co_return;
    };

    coro::run(loop, task());
    ASSERT_TRUE(first_response.has_value());
    EXPECT_EQ(first_response->text(), "one");
    ASSERT_TRUE(second_response.has_value());
    EXPECT_EQ(second_response->text(), "two");
    // The second exchange reused connection 1; close() retired it only after completion.
    EXPECT_EQ(calls_before_third, 1);
    ASSERT_TRUE(third_response.has_value());
    EXPECT_EQ(third_response->text(), "three");
    EXPECT_EQ(factory->tcp_calls, 2);
}

}  // namespace
