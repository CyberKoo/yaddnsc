//
// Unit tests for http::ConnectionPool and pooled http::exchange
// (src/infrastructure/http/connection_pool.cpp, exchange.cpp,
// detail/h1_connection.cpp, and detail/redirect_exchange.cpp).
//
// Covers: lost-connection replay, keep-alive request budgets and client-side
// idle TTL, LRU eviction (never evicting active connections), PoolKey isolation
// (address family, bind interface), sharing one pool across distinct Options,
// concurrent HTTP/1.x connection scaling, pooled cross-origin redirects,
// validation before dialing, and close().
//
// NOTE: ASSERT_* macros expand to `return;`, which is ill-formed inside a
// coroutine body; the coroutines here use EXPECT_* only.
//

#include "infrastructure/http/connection_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <expected>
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
#include "domain/error/dns_error_info.h"
#include "domain/network/address_family.h"
#include "domain/network/inet_address.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/exchange.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/stream.h"

namespace {

using namespace std::chrono_literals;

using http::ConnectionPool;
using http::Error;
using http::ErrorCode;
using http::Options;
using http::PoolOptions;
using http::Request;

const Request NO_REQUEST;
const std::string BASE_URL = "http://203.0.113.10:8080";

[[nodiscard]] std::string ok_with_max(const unsigned max) {
    return "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nKeep-Alive: max=" + std::to_string(max) + "\r\n\r\n";
}

const std::string OK = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
const std::string EMPTY;

struct Behaviour {
    std::string incoming{};
    std::vector<bool> connect_results{};
    bool connect_afterwards{true};
    std::chrono::milliseconds read_stall{};
};

struct ConnectionRecord {
    std::string sent;
    std::atomic_bool healthy{true};
    std::atomic_bool closed{false};
    std::optional<std::string> bind_interface{};
    std::optional<std::string> sni{};
};

class ScriptedStream : public net::Stream {
public:
    ScriptedStream(Behaviour behaviour, std::shared_ptr<ConnectionRecord> record)
        : behaviour_(std::move(behaviour)), record_(std::move(record)) {}

    [[nodiscard]] coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
        const std::size_t index = connect_calls_++;
        const bool ok = index < behaviour_.connect_results.size() ? behaviour_.connect_results[index]
                                                                  : behaviour_.connect_afterwards;
        co_return ok ? std::expected<void, net::IoError>{} : std::unexpected(net::IoError::CONNECTION_FAILED);
    }

    [[nodiscard]] coro::Task<std::expected<std::size_t, net::IoError>> read_some(
        const std::span<std::uint8_t> buf) override {
        if (buf.empty()) {
            co_return 0;
        }
        if (behaviour_.read_stall.count() > 0 && !stalled_) {
            stalled_ = true;
            co_await coro::sleep_for(behaviour_.read_stall);
        }
        if (cursor_ >= behaviour_.incoming.size()) {
            co_return std::unexpected(net::IoError::END_OF_STREAM);
        }
        const std::size_t available = behaviour_.incoming.size() - cursor_;
        const std::size_t count = std::min({buf.size(), available});
        std::memcpy(buf.data(), behaviour_.incoming.data() + cursor_, count);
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
        record_->sent.append(reinterpret_cast<const char*>(data.data()), data.size());
        co_return {};
    }

    void close() noexcept override { record_->closed.store(true); }

    [[nodiscard]] bool connected() const noexcept override { return record_->healthy.load(); }

private:
    Behaviour behaviour_;
    std::shared_ptr<ConnectionRecord> record_;
    std::size_t connect_calls_{0};
    std::size_t cursor_{0};
    bool stalled_{false};
};

class ScriptedFactory final : public net::StreamFactory {
public:
    explicit ScriptedFactory(std::deque<Behaviour> behaviours = {}) : behaviours_(std::move(behaviours)) {}

    [[nodiscard]] std::unique_ptr<net::Stream> create_tls(domain::InetAddress, std::uint16_t,
                                                          const net::ConnectOptions& connect_opts,
                                                          const net::TlsOptions& tls_opts,
                                                          std::shared_ptr<const net::TlsContext>) override {
        ++tls_calls;
        return open(connect_opts.interface, tls_opts.sni_hostname);
    }

    [[nodiscard]] std::unique_ptr<net::Stream> create_tcp(domain::InetAddress, std::uint16_t,
                                                          const net::ConnectOptions& connect_opts) override {
        ++tcp_calls;
        return open(connect_opts.interface, std::nullopt);
    }

    [[nodiscard]] const std::vector<std::shared_ptr<ConnectionRecord>>& connections() const noexcept {
        return records_;
    }

    [[nodiscard]] const std::string& sent_on(const std::size_t index) const { return records_.at(index)->sent; }

    [[nodiscard]] bool closed(const std::size_t index) const { return records_.at(index)->closed.load(); }

    void drop(const std::size_t index) const { records_.at(index)->healthy.store(false); }

    void queue(Behaviour behaviour) { behaviours_.push_back(std::move(behaviour)); }

    int tcp_calls{0};
    int tls_calls{0};

private:
    [[nodiscard]] std::unique_ptr<net::Stream> open(const std::optional<std::string>& iface,
                                                    const std::optional<std::string>& sni) {
        Behaviour behaviour;
        if (!behaviours_.empty()) {
            behaviour = std::move(behaviours_.front());
            behaviours_.pop_front();
        }
        auto record = std::make_shared<ConnectionRecord>();
        record->bind_interface = iface;
        record->sni = sni;
        records_.push_back(record);
        return std::make_unique<ScriptedStream>(std::move(behaviour), std::move(record));
    }

    std::deque<Behaviour> behaviours_;
    std::vector<std::shared_ptr<ConnectionRecord>> records_;
};

[[nodiscard]] std::shared_ptr<ScriptedFactory> factory_for(std::deque<Behaviour> behaviours) {
    return std::make_shared<ScriptedFactory>(std::move(behaviours));
}

[[nodiscard]] Options options_for(const std::shared_ptr<ScriptedFactory>& factory) {
    Options options;
    options.factory = factory;
    options.connect_timeout = 0ms;
    return options;
}

// ---------------------------------------------------------------------------
// Lost-connection replay policy
// ---------------------------------------------------------------------------

TEST(HttpConnectionPoolReplay, idempotentMethods_AreReplayedOnARebuiltConnection) {
    for (const auto method :
         {http::Method::GET, http::Method::HEAD, http::Method::OPTIONS, http::Method::PUT, http::Method::DELETE}) {
        SCOPED_TRACE(static_cast<int>(method));
        auto factory = factory_for({Behaviour{.incoming = EMPTY}, Behaviour{.incoming = OK}});
        const Options options = options_for(factory);
        ConnectionPool pool;
        Request request;
        request.method = method;

        const auto response = coro::run(http::exchange(BASE_URL + "/x", request, options, &pool));

        ASSERT_TRUE(response.has_value());
        EXPECT_EQ(response->status(), 200);
        EXPECT_EQ(factory->tcp_calls, 2);
    }
}

TEST(HttpConnectionPoolReplay, nonIdempotentMethods_AreNotReplayedByDefault) {
    for (const auto method : {http::Method::POST, http::Method::PATCH}) {
        SCOPED_TRACE(static_cast<int>(method));
        auto factory = factory_for({Behaviour{.incoming = EMPTY}});
        const Options options = options_for(factory);
        ConnectionPool pool;
        Request request;
        request.method = method;

        const auto response = coro::run(http::exchange(BASE_URL + "/x", request, options, &pool));

        ASSERT_FALSE(response.has_value());
        EXPECT_EQ(response.error().code, ErrorCode::CONNECTION_LOST);
        EXPECT_EQ(factory->tcp_calls, 1);
    }
}

TEST(HttpConnectionPoolReplay, replaySafeRequest_OnAReusedConnection_IsReplayed) {
    auto factory = factory_for({Behaviour{.incoming = OK}, Behaviour{.incoming = OK}});
    const Options options = options_for(factory);
    ConnectionPool pool;
    Request request;
    request.method = http::Method::POST;
    request.replay_safe = true;

    ASSERT_TRUE(coro::run(http::exchange(BASE_URL + "/first", request, options, &pool)).has_value());
    const auto second = coro::run(http::exchange(BASE_URL + "/second", request, options, &pool));
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->status(), 200);
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolReplay, lostTwice_ReportsTheError) {
    auto factory = factory_for({Behaviour{.incoming = EMPTY}, Behaviour{.incoming = EMPTY}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    const auto response = coro::run(http::exchange(BASE_URL + "/x", NO_REQUEST, options, &pool));

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::CONNECTION_LOST);
    EXPECT_EQ(factory->tcp_calls, 2);
}

// ---------------------------------------------------------------------------
// Keep-alive budget, reuse, and client-side idle TTL
// ---------------------------------------------------------------------------

TEST(HttpConnectionPoolKeepAlive, budgetOfZero_RetiresTheConnectionAfterOneExchange) {
    auto factory = factory_for({Behaviour{.incoming = ok_with_max(0)}, Behaviour{.incoming = ok_with_max(0)}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(pool.idle_connection_count(), 0U);
    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolKeepAlive, repeatedBudget_IsClampedToTheLowerValue) {
    auto factory = factory_for({Behaviour{.incoming = ok_with_max(5) + ok_with_max(0)}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 1);
    EXPECT_EQ(pool.idle_connection_count(), 0U);

    factory->queue(Behaviour{.incoming = OK});
    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/third", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolKeepAlive, clientIdleTimeout_RetiresIdleConnection) {
    auto factory = factory_for({Behaviour{.incoming = OK + OK}, Behaviour{.incoming = OK}});
    const Options options = options_for(factory);
    ConnectionPool pool{PoolOptions{.idle_timeout = 30s}};
    coro::ManualClock clock;
    coro::Loop loop{clock};

    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
        clock.advance(29s);
        EXPECT_TRUE((co_await http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool)).has_value());
        EXPECT_EQ(factory->tcp_calls, 1);
        clock.advance(30s);
        EXPECT_TRUE((co_await http::exchange(BASE_URL + "/third", NO_REQUEST, options, &pool)).has_value());
        EXPECT_EQ(factory->tcp_calls, 2);
        EXPECT_TRUE(factory->closed(0));
    }());
}

TEST(HttpConnectionPoolReuse, keepAliveFalse_ClosesAfterOneExchange) {
    auto factory = factory_for({Behaviour{.incoming = OK}, Behaviour{.incoming = OK}});
    Options options = options_for(factory);
    options.keep_alive = false;
    ConnectionPool pool;

    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
    EXPECT_NE(factory->sent_on(0).find("Connection: close"), std::string::npos);
    EXPECT_EQ(pool.idle_connection_count(), 0U);
    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolReuse, peerAskingToCloseEndsTheConnectionAfterOneExchange) {
    const std::string closed = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    auto factory = factory_for({Behaviour{.incoming = closed}, Behaviour{.incoming = OK}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolReuse, http10PeerNeedsAnExplicitKeepAlive) {
    const std::string plain = "HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n";
    auto factory = factory_for({Behaviour{.incoming = plain + plain}, Behaviour{.incoming = plain}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolReuse, http10PeerThatOptsInIsReused) {
    const std::string kept = "HTTP/1.0 200 OK\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n";
    auto factory = factory_for({Behaviour{.incoming = kept + kept}, Behaviour{.incoming = kept}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 1);
}

// ---------------------------------------------------------------------------
// Concurrency, LRU eviction, shared pool, and PoolKey isolation
// ---------------------------------------------------------------------------

TEST(HttpConnectionPoolConcurrency, overlappingH1Exchanges_OpenDistinctConnectionsWithoutQueueing) {
    auto factory =
        factory_for({Behaviour{.incoming = OK, .read_stall = 50ms}, Behaviour{.incoming = OK, .read_stall = 50ms}});
    const Options options = options_for(factory);
    ConnectionPool pool;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    bool ok1 = false;
    bool ok2 = false;

    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            auto first = group.spawn(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool));
            auto second = group.spawn(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool));
            ok1 = (co_await first).has_value();
            ok2 = (co_await second).has_value();
        });
    }());

    EXPECT_TRUE(ok1);
    EXPECT_TRUE(ok2);
    EXPECT_EQ(factory->tcp_calls, 2);
    EXPECT_EQ(clock.now(), coro::TimePoint{50ms});
    EXPECT_EQ(pool.idle_connection_count(), 2U);
    EXPECT_EQ(pool.active_connection_count(), 0U);
}

TEST(HttpConnectionPoolLru, evictsLeastRecentlyUsedIdleConnection) {
    auto factory = factory_for({Behaviour{.incoming = OK + OK}, Behaviour{.incoming = OK}, Behaviour{.incoming = OK},
                                Behaviour{.incoming = OK}});
    const Options options = options_for(factory);
    ConnectionPool pool{PoolOptions{.max_idle_connections = 2}};

    ASSERT_TRUE(coro::run(http::exchange("http://203.0.113.1:8080/a", NO_REQUEST, options, &pool)).has_value());
    ASSERT_TRUE(coro::run(http::exchange("http://203.0.113.2:8080/b", NO_REQUEST, options, &pool)).has_value());
    ASSERT_TRUE(coro::run(http::exchange("http://203.0.113.1:8080/a2", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 2);
    ASSERT_TRUE(coro::run(http::exchange("http://203.0.113.3:8080/c", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(pool.idle_connection_count(), 2U);
    EXPECT_FALSE(factory->closed(0));
    EXPECT_TRUE(factory->closed(1));
    EXPECT_FALSE(factory->closed(2));
}

TEST(HttpConnectionPoolLru, neverEvictsActiveConnectionWhenPoolIsFull) {
    auto factory =
        factory_for({Behaviour{.incoming = OK, .read_stall = 50ms}, Behaviour{.incoming = OK, .read_stall = 50ms}});
    const Options options = options_for(factory);
    ConnectionPool pool{PoolOptions{.max_idle_connections = 1}};
    coro::ManualClock clock;
    coro::Loop loop{clock};
    bool ok1 = false;
    bool ok2 = false;

    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            auto first = group.spawn(http::exchange("http://203.0.113.1:8080/a", NO_REQUEST, options, &pool));
            auto second = group.spawn(http::exchange("http://203.0.113.2:8080/b", NO_REQUEST, options, &pool));
            ok1 = (co_await first).has_value();
            ok2 = (co_await second).has_value();
        });
    }());

    EXPECT_TRUE(ok1);
    EXPECT_TRUE(ok2);
    EXPECT_EQ(factory->tcp_calls, 2);
    EXPECT_EQ(pool.idle_connection_count(), 1U);
    EXPECT_EQ(pool.active_connection_count(), 0U);
}

TEST(HttpConnectionPoolKey, isolatesAddressFamilyAndBindInterface) {
    auto factory = factory_for({Behaviour{.incoming = OK}, Behaviour{.incoming = OK}, Behaviour{.incoming = OK}});
    Options base = options_for(factory);
    base.resolve = [](std::string, std::optional<domain::AddressFamily> family)
        -> coro::Task<std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo>> {
        if (family == domain::AddressFamily::IPV6) {
            co_return std::vector<domain::InetAddress>{*domain::InetAddress::parse("2001:db8::1")};
        }
        co_return std::vector<domain::InetAddress>{*domain::InetAddress::parse("203.0.113.10")};
    };
    ConnectionPool pool;

    Options v4_opts = base;
    v4_opts.address_family = domain::AddressFamily::IPV4;
    Options v6_opts = base;
    v6_opts.address_family = domain::AddressFamily::IPV6;
    Options bound_opts = v4_opts;
    bound_opts.connect.interface = "eth0";

    ASSERT_TRUE(coro::run(http::exchange("http://dual.example.test/ip", NO_REQUEST, v4_opts, &pool)).has_value());
    ASSERT_TRUE(coro::run(http::exchange("http://dual.example.test/ip", NO_REQUEST, v6_opts, &pool)).has_value());
    ASSERT_TRUE(coro::run(http::exchange("http://dual.example.test/ip", NO_REQUEST, bound_opts, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 3);
    EXPECT_EQ(factory->connections().at(2)->bind_interface, std::optional<std::string>{"eth0"});
}

TEST(HttpConnectionPoolSharing, distinctOptions_ShareOnePool) {
    auto factory = factory_for(
        {Behaviour{.incoming = std::string{"HTTP/1.1 302 Found\r\nLocation: /one\r\nContent-Length: 4\r\n\r\nbody"} +
                               "HTTP/1.1 302 Found\r\nLocation: /two\r\nContent-Length: 0\r\n\r\n" + OK}});
    ConnectionPool pool;
    Options no_redirect_opts = options_for(factory);
    no_redirect_opts.follow_redirects = false;
    Options redirect_opts = options_for(factory);
    redirect_opts.follow_redirects = true;

    const auto first = coro::run(http::exchange(BASE_URL + "/start", NO_REQUEST, no_redirect_opts, &pool));
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->status(), 302);
    EXPECT_EQ(first->text(), "body");

    const auto second = coro::run(http::exchange(BASE_URL + "/start", NO_REQUEST, redirect_opts, &pool));
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->status(), 200);
    EXPECT_EQ(factory->tcp_calls, 1);
}

// ---------------------------------------------------------------------------
// Connect, resolve, validation, and redirect paths
// ---------------------------------------------------------------------------

TEST(HttpConnectionPoolConnect, unresolvableHost_IsReported) {
    auto factory = factory_for({});
    const Options options = options_for(factory);
    ConnectionPool pool;

    const auto response = coro::run(http::exchange("http://example.test/x", NO_REQUEST, options, &pool));

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::RESOLVE_FAILED);
    EXPECT_EQ(factory->tcp_calls, 0);
}

TEST(HttpConnectionPoolConnect, refusedConnection_IsReported) {
    auto factory = factory_for({Behaviour{.connect_results = {false}}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    const auto response = coro::run(http::exchange(BASE_URL + "/x", NO_REQUEST, options, &pool));

    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error().code, ErrorCode::CONNECT_FAILED);
    EXPECT_EQ(response.error().message, R"(Cannot connect to "203.0.113.10")");
}

TEST(HttpConnectionPoolConnect, deadConnection_IsDroppedAndReplaced) {
    auto factory = factory_for({Behaviour{.incoming = OK}, Behaviour{.incoming = OK}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    ASSERT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
    factory->drop(0);

    const auto second = coro::run(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool));
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolConnect, unhealthyReusedStream_RedialsFreshConnectionEvenForPost) {
    // Reused connection fails pre-send health check (`definitely_unprocessed`),
    // so even a non-idempotent POST retries once on a fresh connection.
    auto factory =
        factory_for({Behaviour{.incoming = OK, .connect_results = {true, false}}, Behaviour{.incoming = OK}});
    const Options options = options_for(factory);
    ConnectionPool pool;
    Request post;
    post.method = http::Method::POST;

    ASSERT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());

    const auto second = coro::run(http::exchange(BASE_URL + "/second", post, options, &pool));
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->status(), 200);
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolConnect, unhealthyReusedStream_ReportsFreshDialFailure) {
    auto factory = factory_for(
        {Behaviour{.incoming = OK, .connect_results = {true, false}}, Behaviour{.connect_results = {false}}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    ASSERT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());

    const auto second = coro::run(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool));
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error().code, ErrorCode::CONNECT_FAILED);
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolValidation, rejectsUpgradeAndInvalidHeadersBeforeConnecting) {
    auto factory = factory_for({});
    const Options options = options_for(factory);
    ConnectionPool pool;

    Request upgrade;
    upgrade.headers.emplace("Upgrade", "websocket");
    const auto upgrade_res = coro::run(http::exchange(BASE_URL + "/x", upgrade, options, &pool));
    ASSERT_FALSE(upgrade_res.has_value());
    EXPECT_EQ(upgrade_res.error().code, ErrorCode::UNSUPPORTED_PROTOCOL);

    Request crlf;
    crlf.headers.emplace("X-Test", "bad\r\nInjected: 1");
    const auto crlf_res = coro::run(http::exchange(BASE_URL + "/x", crlf, options, &pool));
    ASSERT_FALSE(crlf_res.has_value());
    EXPECT_EQ(crlf_res.error().code, ErrorCode::INVALID_REQUEST);

    EXPECT_EQ(factory->tcp_calls, 0);
}

TEST(HttpConnectionPoolRedirect, sameOrigin_StaysOnTheReusedConnection) {
    auto factory =
        factory_for({Behaviour{.incoming = "HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n" + OK}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    const auto response = coro::run(http::exchange(BASE_URL + "/start", NO_REQUEST, options, &pool));

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status(), 200);
    EXPECT_EQ(factory->tcp_calls, 1);
    const auto& sent = factory->sent_on(0);
    EXPECT_NE(sent.find("GET /start HTTP/1.1\r\n"), std::string::npos);
    EXPECT_NE(sent.find("GET /next HTTP/1.1\r\n"), std::string::npos);
}

TEST(HttpConnectionPoolRedirect, crossOrigin_PoolsBothOriginsForSubsequentExchanges) {
    auto factory =
        factory_for({Behaviour{.incoming = "HTTP/1.1 302 Found\r\nLocation: http://203.0.113.20:8080/other\r\n"
                                           "Content-Length: 0\r\n\r\n" +
                                           OK},
                     Behaviour{.incoming = OK + OK}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    const auto response = coro::run(http::exchange(BASE_URL + "/start", NO_REQUEST, options, &pool));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status(), 200);
    EXPECT_EQ(factory->tcp_calls, 2);
    EXPECT_EQ(pool.idle_connection_count(), 2U);

    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/again", NO_REQUEST, options, &pool)).has_value());
    EXPECT_TRUE(coro::run(http::exchange("http://203.0.113.20:8080/again", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolFailure, close_DropsIdleConnectionsForTheNextExchange) {
    auto factory = factory_for({Behaviour{.incoming = OK}, Behaviour{.incoming = OK}});
    const Options options = options_for(factory);
    ConnectionPool pool;

    ASSERT_TRUE(coro::run(http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 1);
    EXPECT_EQ(pool.idle_connection_count(), 1U);

    pool.close();
    EXPECT_EQ(pool.idle_connection_count(), 0U);
    EXPECT_TRUE(factory->closed(0));

    EXPECT_TRUE(coro::run(http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool)).has_value());
    EXPECT_EQ(factory->tcp_calls, 2);
}

TEST(HttpConnectionPoolLru, bucketLookup_SelectsMruForKeyAndSweepsOnlyExpiredEntries) {
    auto factory = factory_for({});
    // 1. Two concurrent connections for host A: conn 0 finishes first, conn 1 finishes second (MRU).
    factory->queue(Behaviour{.incoming = OK + OK, .read_stall = 10ms});
    factory->queue(Behaviour{.incoming = OK + OK, .read_stall = 20ms});
    // 2. Host B gets a short peer Keep-Alive timeout (2s); 20 other origins get default 30s idle TTL.
    factory->queue(Behaviour{.incoming = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nKeep-Alive: timeout=2\r\n\r\n"});
    for (int i = 0; i < 20; ++i) {
        factory->queue(Behaviour{.incoming = OK + OK});
    }

    const Options options = options_for(factory);
    ConnectionPool pool{PoolOptions{.max_idle_connections = 64, .idle_timeout = 30s}};
    coro::ManualClock clock;
    coro::Loop loop{clock};

    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            auto a0 = group.spawn(http::exchange("http://203.0.113.1:8080/a0", NO_REQUEST, options, &pool));
            auto a1 = group.spawn(http::exchange("http://203.0.113.1:8080/a1", NO_REQUEST, options, &pool));
            EXPECT_TRUE((co_await a0).has_value());
            EXPECT_TRUE((co_await a1).has_value());
        });

        EXPECT_TRUE((co_await http::exchange("http://203.0.113.2:8080/b", NO_REQUEST, options, &pool)).has_value());
        for (int i = 0; i < 20; ++i) {
            const std::string url = "http://203.0.113." + std::to_string(10 + i) + ":8080/k";
            EXPECT_TRUE((co_await http::exchange(url, NO_REQUEST, options, &pool)).has_value());
        }
        EXPECT_EQ(pool.idle_connection_count(), 23U);

        // Advance past host B's 2s timeout (but well before host A/others' 30s TTL).
        clock.advance(3s);

        // Acquiring for host A sweeps host B's expired entry and reuses host A's MRU connection (conn 1).
        EXPECT_TRUE(
            (co_await http::exchange("http://203.0.113.1:8080/a-reuse", NO_REQUEST, options, &pool)).has_value());
        EXPECT_EQ(factory->tcp_calls, 23);
        EXPECT_TRUE(factory->closed(2));
        EXPECT_FALSE(factory->closed(0));
        EXPECT_FALSE(factory->closed(1));
        EXPECT_NE(factory->sent_on(1).find("GET /a-reuse "), std::string::npos);
        EXPECT_EQ(factory->sent_on(0).find("GET /a-reuse "), std::string::npos);
        EXPECT_EQ(pool.idle_connection_count(), 22U);
    }());
}

void destroy_pool_during_active_lease() {
    class NotifyingStream final : public net::Stream {
    public:
        explicit NotifyingStream(coro::Notification& entered) noexcept : entered_(entered) {}

        [[nodiscard]] coro::Task<std::expected<void, net::IoError>> ensure_connected() override { co_return {}; }

        [[nodiscard]] coro::Task<std::expected<std::size_t, net::IoError>> read_some(std::span<std::uint8_t>) override {
            entered_.notify();
            co_await coro::sleep_for(1h);
            co_return std::unexpected(net::IoError::END_OF_STREAM);
        }

        [[nodiscard]] coro::Task<std::expected<void, net::IoError>> read_exact(std::span<std::uint8_t>) override {
            co_return std::unexpected(net::IoError::END_OF_STREAM);
        }

        [[nodiscard]] coro::Task<std::expected<void, net::IoError>> send_all(std::span<const std::uint8_t>) override {
            co_return {};
        }

        void close() noexcept override {}

        [[nodiscard]] bool connected() const noexcept override { return true; }

    private:
        coro::Notification& entered_;
    };

    class NotifyingFactory final : public net::StreamFactory {
    public:
        explicit NotifyingFactory(coro::Notification& entered) noexcept : entered_(entered) {}

        [[nodiscard]] std::unique_ptr<net::Stream> create_tls(domain::InetAddress, std::uint16_t,
                                                              const net::ConnectOptions&, const net::TlsOptions&,
                                                              std::shared_ptr<const net::TlsContext>) override {
            return std::make_unique<NotifyingStream>(entered_);
        }

        [[nodiscard]] std::unique_ptr<net::Stream> create_tcp(domain::InetAddress, std::uint16_t,
                                                              const net::ConnectOptions&) override {
            return std::make_unique<NotifyingStream>(entered_);
        }

    private:
        coro::Notification& entered_;
    };

    coro::Notification read_entered;
    Options options;
    options.factory = std::make_shared<NotifyingFactory>(read_entered);
    options.connect_timeout = 0ms;
    auto pool = std::make_unique<ConnectionPool>();
    coro::ManualClock clock;
    coro::Loop loop{clock};

    coro::run(loop, [&]() -> coro::Task<void> {
        auto run_exchange = [&]() -> coro::Task<void> {
            [[maybe_unused]] const auto res = co_await http::exchange(BASE_URL + "/x", NO_REQUEST, options, pool.get());
        };
        auto destroy_early = [&]() -> coro::Task<void> {
            co_await read_entered.wait();
            pool.reset();
        };
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_exchange());
            group.spawn(destroy_early());
            co_return;
        });
    }());
}

void destroy_pool_during_resolve() {
    coro::Notification resolve_entered;
    auto factory = factory_for({});
    Options options = options_for(factory);
    options.resolve = [&resolve_entered](std::string, std::optional<domain::AddressFamily>)
        -> coro::Task<std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo>> {
        resolve_entered.notify();
        co_await coro::sleep_for(1h);
        co_return std::vector<domain::InetAddress>{*domain::InetAddress::parse("203.0.113.10")};
    };
    auto pool = std::make_unique<ConnectionPool>();
    coro::ManualClock clock;
    coro::Loop loop{clock};

    coro::run(loop, [&]() -> coro::Task<void> {
        auto run_exchange = [&]() -> coro::Task<void> {
            [[maybe_unused]] const auto res =
                co_await http::exchange("http://example.test/x", NO_REQUEST, options, pool.get());
        };
        auto destroy_early = [&]() -> coro::Task<void> {
            co_await resolve_entered.wait();
            pool.reset();
        };
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_exchange());
            group.spawn(destroy_early());
            co_return;
        });
    }());
}

TEST(HttpConnectionPoolDeathTest, Destructor_WithActiveExchange_Terminates) {
    // 1. Destroying ConnectionPool while a leased exchange is parked terminates.
    EXPECT_DEATH(destroy_pool_during_active_lease(), "");

    // 2. Destroying ConnectionPool while dial/resolve is parked (before LeaseGuard) terminates.
    EXPECT_DEATH(destroy_pool_during_resolve(), "");
}

TEST(HttpConnectionPoolKeepAlive, extremeIdleTimeout_SaturatesWithoutOverflow) {
    auto factory = factory_for({Behaviour{.incoming = OK + OK}});
    const Options options = options_for(factory);
    ConnectionPool pool{PoolOptions{.idle_timeout = std::chrono::seconds::max()}};
    coro::ManualClock clock;
    coro::Loop loop{clock};

    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await http::exchange(BASE_URL + "/first", NO_REQUEST, options, &pool)).has_value());
        EXPECT_EQ(pool.idle_connection_count(), 1U);
        clock.advance(24h);
        EXPECT_TRUE((co_await http::exchange(BASE_URL + "/second", NO_REQUEST, options, &pool)).has_value());
        EXPECT_EQ(factory->tcp_calls, 1);
        EXPECT_EQ(pool.idle_connection_count(), 1U);
    }());
}

TEST(HttpConnectionPoolFailure, close_DuringAcquireOrDialWindow_NeverFailsPostWithConnectionLost) {
    class NotifyOnConnectStream final : public ScriptedStream {
    public:
        NotifyOnConnectStream(Behaviour behaviour, std::shared_ptr<ConnectionRecord> record,
                              coro::Notification& connected_note)
            : ScriptedStream(std::move(behaviour), std::move(record)), connected_note_(connected_note) {}

        [[nodiscard]] coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
            connected_note_.notify();
            co_return co_await ScriptedStream::ensure_connected();
        }

    private:
        coro::Notification& connected_note_;
    };

    class NotifyOnConnectFactory final : public net::StreamFactory {
    public:
        NotifyOnConnectFactory(coro::Notification& note, std::string incoming)
            : note_(note), incoming_(std::move(incoming)) {}

        [[nodiscard]] std::unique_ptr<net::Stream> create_tls(domain::InetAddress, std::uint16_t,
                                                              const net::ConnectOptions&, const net::TlsOptions&,
                                                              std::shared_ptr<const net::TlsContext>) override {
            return make();
        }

        [[nodiscard]] std::unique_ptr<net::Stream> create_tcp(domain::InetAddress, std::uint16_t,
                                                              const net::ConnectOptions&) override {
            return make();
        }

        [[nodiscard]] bool closed(const std::size_t index) const { return records_.at(index)->closed.load(); }

    private:
        [[nodiscard]] std::unique_ptr<net::Stream> make() {
            auto record = std::make_shared<ConnectionRecord>();
            records_.push_back(record);
            return std::make_unique<NotifyOnConnectStream>(Behaviour{.incoming = incoming_}, std::move(record), note_);
        }

        coro::Notification& note_;
        std::string incoming_;
        std::vector<std::shared_ptr<ConnectionRecord>> records_;
    };

    Request post;
    post.method = http::Method::POST;

    // 1. Sweep close() across ready-queue turns around dial() returning a fresh LeaseGuard.
    for (int checkpoints = 0; checkpoints <= 5; ++checkpoints) {
        SCOPED_TRACE(checkpoints);
        coro::Notification connected_note;
        auto factory = std::make_shared<NotifyOnConnectFactory>(connected_note, OK);
        Options options;
        options.factory = factory;
        options.connect_timeout = 0ms;
        ConnectionPool pool;
        coro::ManualClock clock;
        coro::Loop loop{clock};
        std::optional<std::expected<http::Response, Error>> res;

        auto run_post = [](ConnectionPool& p, const Options& opts, const Request& req,
                           std::optional<std::expected<http::Response, Error>>& out) -> coro::Task<void> {
            out = co_await http::exchange(BASE_URL + "/post", req, opts, &p);
        };
        auto run_close = [](ConnectionPool& p, coro::Notification& note, const int n) -> coro::Task<void> {
            co_await note.wait();
            for (int i = 0; i < n; ++i) {
                co_await coro::checkpoint();
            }
            p.close();
        };

        coro::run(loop, [&]() -> coro::Task<void> {
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_post(pool, options, post, res));
                group.spawn(run_close(pool, connected_note, checkpoints));
                co_return;
            });
        }());

        ASSERT_TRUE(res.has_value());
        ASSERT_TRUE(res->has_value()) << res->error().message;
        EXPECT_EQ((*res)->status(), 200);
        EXPECT_EQ(pool.idle_connection_count(), 0U);
        EXPECT_EQ(pool.active_connection_count(), 0U);
        EXPECT_TRUE(factory->closed(0));
    }

    // 2. Sweep close() across ready-queue turns around acquire() returning a reused idle LeaseGuard.
    for (int checkpoints = 0; checkpoints <= 3; ++checkpoints) {
        SCOPED_TRACE(checkpoints);
        auto factory = factory_for({Behaviour{.incoming = OK + OK}, Behaviour{.incoming = OK}});
        const Options options = options_for(factory);
        ConnectionPool pool;
        coro::ManualClock clock;
        coro::Loop loop{clock};
        std::optional<std::expected<http::Response, Error>> res;

        auto run_post = [](ConnectionPool& p, const Options& opts, const Request& req,
                           std::optional<std::expected<http::Response, Error>>& out) -> coro::Task<void> {
            out = co_await http::exchange(BASE_URL + "/post", req, opts, &p);
        };
        auto run_close = [](ConnectionPool& p, const int n) -> coro::Task<void> {
            for (int i = 0; i < n; ++i) {
                co_await coro::checkpoint();
            }
            p.close();
        };

        coro::run(loop, [&]() -> coro::Task<void> {
            EXPECT_TRUE((co_await http::exchange(BASE_URL + "/warm", NO_REQUEST, options, &pool)).has_value());
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_post(pool, options, post, res));
                group.spawn(run_close(pool, checkpoints));
                co_return;
            });
        }());

        ASSERT_TRUE(res.has_value());
        ASSERT_TRUE(res->has_value()) << res->error().message;
        EXPECT_EQ((*res)->status(), 200);
        EXPECT_EQ(pool.active_connection_count(), 0U);
        EXPECT_TRUE(factory->closed(0));
        if (factory->tcp_calls == 1) {
            EXPECT_EQ(pool.idle_connection_count(), 0U);
        } else {
            EXPECT_EQ(factory->tcp_calls, 2);
            EXPECT_EQ(pool.idle_connection_count(), 1U);
            EXPECT_FALSE(factory->closed(1));
        }
    }
}

}  // namespace
