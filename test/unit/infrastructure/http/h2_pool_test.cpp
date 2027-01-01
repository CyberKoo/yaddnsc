//
// Zero-wall-clock unit tests for HTTP/2 protocol negotiation, ConnectionPool
// multiplexing, PoolKey isolation, GOAWAY retry, idle timeout / deferred close,
// and unpooled HTTP/2 exchanges.
//

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "coro/coro.h"
#include "domain/network/inet_address.h"
#include "infrastructure/http/connection_pool.h"
#include "infrastructure/http/detail/protocol_negotiation.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/exchange.h"
#include "infrastructure/http/h2_runtime.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/transport/step_stream.h"
#include "infrastructure/network/transport/stream.h"

#include "h2_test_peer.hpp"

namespace {

using namespace std::chrono_literals;

using http::ConnectionPool;
using http::ErrorCode;
using http::H2Runtime;
using http::HttpVersion;
using http::Method;
using http::Options;
using http::PoolOptions;
using http::Request;
using http::detail::effective_tls_options;
using test_h2::InMemoryServerPeer;
using test_h2::PeerRequest;
using test_h2::PeerResponse;

std::string_view req_path(const PeerRequest& req) {
    const auto it = req.headers.find(":path");
    return it != req.headers.end() ? std::string_view(it->second) : std::string_view{};
}

PeerResponse ok_response(std::string body) {
    return PeerResponse{.status = "200",
                        .headers = {{"content-type", "text/plain"}},
                        .body = std::move(body),
                        .trailers = {},
                        .defer_headers = false};
}

class FakeH2Stream final : public net::Stream, public net::StepStream {
public:
    explicit FakeH2Stream(InMemoryServerPeer& peer) : peer_(peer) {}

    net::StepStream* as_step_stream() noexcept override { return this; }

    std::string_view negotiated_alpn() const noexcept override { return "h2"; }

    coro::Task<std::expected<void, net::IoError>> ensure_connected() override { co_return {}; }

    coro::Task<std::expected<std::size_t, net::IoError>> read_some(std::span<std::uint8_t>) override {
        co_return std::unexpected(net::IoError::CONNECTION_FAILED);
    }

    coro::Task<std::expected<void, net::IoError>> read_exact(std::span<std::uint8_t>) override {
        co_return std::unexpected(net::IoError::CONNECTION_FAILED);
    }

    coro::Task<std::expected<void, net::IoError>> send_all(std::span<const std::uint8_t>) override {
        co_return std::unexpected(net::IoError::CONNECTION_FAILED);
    }

    bool connected() const noexcept override { return connected_; }

    void close() noexcept override {
        connected_ = false;
        ready_.notify();
    }

    net::StepResult try_read(std::span<std::uint8_t> buf) noexcept override {
        if (!connected_) {
            return {net::StepStatus::CONNECTION_FAILED, 0};
        }
        if (offset_ < inbound_.size()) {
            const std::size_t n = std::min(buf.size(), inbound_.size() - offset_);
            std::memcpy(buf.data(), inbound_.data() + offset_, n);
            offset_ += n;
            if (offset_ == inbound_.size()) {
                inbound_.clear();
                offset_ = 0;
            }
            return {net::StepStatus::OK, n};
        }
        if (eof_pending_) {
            return {net::StepStatus::END_OF_STREAM, 0};
        }
        return {net::StepStatus::WANT_READ, 0};
    }

    net::StepResult try_write(std::span<const std::uint8_t> data) noexcept override {
        if (!connected_) {
            return {net::StepStatus::CONNECTION_FAILED, 0};
        }
        if (!peer_.receive(data)) {
            return {net::StepStatus::CONNECTION_FAILED, 0};
        }
        pull();
        return {net::StepStatus::OK, data.size()};
    }

    coro::Task<std::expected<void, net::IoError>> wait_ready(const bool want_read, const bool) override {
        if (want_read && (offset_ < inbound_.size() || eof_pending_)) {
            co_return {};
        }
        if (!connected_) {
            co_return std::unexpected(net::IoError::CONNECTION_FAILED);
        }
        co_await ready_.wait();
        if (!connected_) {
            co_return std::unexpected(net::IoError::CONNECTION_FAILED);
        }
        co_return {};
    }

    void pull() {
        auto bytes = peer_.flush();
        if (!bytes.empty()) {
            inbound_.insert(inbound_.end(), bytes.begin(), bytes.end());
            ready_.notify();
        }
    }

    void inject_eof() noexcept {
        eof_pending_ = true;
        ready_.notify();
    }

private:
    InMemoryServerPeer& peer_;
    bool connected_{true};
    bool eof_pending_{false};
    std::vector<std::uint8_t> inbound_;
    std::size_t offset_{0};
    coro::Notification ready_;
};

class NonStepAlpnH2Stream final : public net::Stream {
public:
    explicit NonStepAlpnH2Stream(int& closed_count, int& write_count)
        : closed_count_(closed_count), write_count_(write_count) {}

    std::string_view negotiated_alpn() const noexcept override { return "h2"; }

    coro::Task<std::expected<void, net::IoError>> ensure_connected() override { co_return {}; }

    coro::Task<std::expected<std::size_t, net::IoError>> read_some(std::span<std::uint8_t>) override {
        co_return std::unexpected(net::IoError::CONNECTION_FAILED);
    }

    coro::Task<std::expected<void, net::IoError>> read_exact(std::span<std::uint8_t>) override {
        co_return std::unexpected(net::IoError::CONNECTION_FAILED);
    }

    coro::Task<std::expected<void, net::IoError>> send_all(std::span<const std::uint8_t>) override {
        ++write_count_;
        co_return std::unexpected(net::IoError::CONNECTION_FAILED);
    }

    bool connected() const noexcept override { return connected_; }

    void close() noexcept override {
        if (connected_) {
            connected_ = false;
            ++closed_count_;
        }
    }

private:
    int& closed_count_;
    int& write_count_;
    bool connected_{true};
};

class FakeH1Stream final : public net::Stream {
public:
    explicit FakeH1Stream(std::string response_bytes) : incoming_(std::move(response_bytes)) {}

    std::string_view negotiated_alpn() const noexcept override { return "http/1.1"; }

    coro::Task<std::expected<void, net::IoError>> ensure_connected() override { co_return {}; }

    coro::Task<std::expected<std::size_t, net::IoError>> read_some(std::span<std::uint8_t> buf) override {
        if (!connected_) {
            co_return std::unexpected(net::IoError::CONNECTION_FAILED);
        }
        if (offset_ >= incoming_.size()) {
            co_await gate_.wait();
            if (!connected_) {
                co_return std::unexpected(net::IoError::END_OF_STREAM);
            }
        }
        const std::size_t n = std::min(buf.size(), incoming_.size() - offset_);
        std::memcpy(buf.data(), incoming_.data() + offset_, n);
        offset_ += n;
        co_return n;
    }

    coro::Task<std::expected<void, net::IoError>> read_exact(std::span<std::uint8_t> buf) override {
        std::size_t done = 0;
        while (done < buf.size()) {
            auto r = co_await read_some(buf.subspan(done));
            if (!r) {
                co_return std::unexpected(r.error());
            }
            done += *r;
        }
        co_return {};
    }

    coro::Task<std::expected<void, net::IoError>> send_all(std::span<const std::uint8_t>) override {
        if (!connected_) {
            co_return std::unexpected(net::IoError::CONNECTION_FAILED);
        }
        co_return {};
    }

    bool connected() const noexcept override { return connected_; }

    void close() noexcept override {
        connected_ = false;
        gate_.notify();
    }

    void append_response(std::string_view bytes) {
        incoming_.append(bytes);
        gate_.notify();
    }

private:
    std::string incoming_;
    std::size_t offset_{0};
    bool connected_{true};
    coro::Notification gate_;
};

class ScriptedFactory final : public net::StreamFactory {
public:
    using Creator = std::function<std::unique_ptr<net::Stream>(const net::TlsOptions&)>;

    explicit ScriptedFactory(Creator creator) : creator_(std::move(creator)) {}

    std::unique_ptr<net::Stream> create_tls(domain::InetAddress, std::uint16_t, const net::ConnectOptions&,
                                            const net::TlsOptions& tls_options,
                                            std::shared_ptr<const net::TlsContext>) override {
        ++tls_dials;
        last_alpn = tls_options.alpn_proto;
        return creator_(tls_options);
    }

    std::unique_ptr<net::Stream> create_tcp(domain::InetAddress, std::uint16_t, const net::ConnectOptions&) override {
        ++tcp_dials;
        return creator_(net::TlsOptions{});
    }

    int tls_dials{0};
    int tcp_dials{0};
    std::vector<unsigned char> last_alpn;

private:
    Creator creator_;
};

coro::Task<void> run_one_exchange(std::string url, Request req, const Options& opts, ConnectionPool* pool,
                                  std::optional<std::expected<http::Response, http::Error>>& out) {
    out.emplace(co_await http::exchange(std::move(url), req, opts, pool));
}

coro::Task<void> release_held_after_all_seen(coro::Notification& all_seen, std::vector<InMemoryServerPeer*>& peers,
                                             std::vector<FakeH2Stream*>& streams, std::vector<std::int32_t>& held_ids,
                                             std::size_t& active_snapshot, ConnectionPool& pool) {
    co_await all_seen.wait();
    active_snapshot = pool.active_connection_count();
    for (std::size_t i = 0; i < held_ids.size(); ++i) {
        EXPECT_TRUE(peers[0]->send_response(held_ids[i], ok_response("resp-" + std::to_string(i))));
    }
    streams[0]->pull();
}

coro::Task<void> release_h1_streams(std::vector<FakeH1Stream*>& streams, std::size_t& active_snapshot,
                                    ConnectionPool& pool) {
    co_await coro::sleep_for(1ms);
    active_snapshot = pool.active_connection_count();
    constexpr std::string_view H1_OK = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    for (auto* s : streams) {
        s->append_response(H1_OK);
    }
}

coro::Task<void> close_pool_while_active(coro::Notification& seen, ConnectionPool& pool, InMemoryServerPeer* srv,
                                         FakeH2Stream* st, const std::int32_t& sid) {
    co_await seen.wait();
    pool.close();
    EXPECT_EQ(pool.active_connection_count(), 1U);
    EXPECT_EQ(pool.idle_connection_count(), 0U);
    EXPECT_TRUE(srv->send_response(sid, ok_response("drained")));
    st->pull();
}

TEST(H2Pool, ProtocolNegotiation_EffectiveTlsOptions) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    const std::vector<unsigned char> expected_auto = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    const std::vector<unsigned char> expected_h2 = {2, 'h', '2'};
    const std::vector<unsigned char> custom_alpn = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};

    {
        Options opts;
        opts.h2_runtime = rt;
        auto tls = effective_tls_options("https", "example.com", opts);
        ASSERT_TRUE(tls.has_value());
        EXPECT_EQ(tls->alpn_proto, expected_auto);
    }
    {
        Options opts;
        opts.version = HttpVersion::V2;
        opts.h2_runtime = rt;
        auto tls = effective_tls_options("https", "example.com", opts);
        ASSERT_TRUE(tls.has_value());
        EXPECT_EQ(tls->alpn_proto, expected_h2);
    }
    {
        Options opts;
        opts.h2_runtime = rt;
        opts.tls.alpn_proto = custom_alpn;
        auto tls = effective_tls_options("https", "example.com", opts);
        ASSERT_TRUE(tls.has_value());
        EXPECT_EQ(tls->alpn_proto, custom_alpn);
    }
    {
        Options opts;
        opts.version = HttpVersion::V1_1;
        opts.h2_runtime = rt;
        auto tls = effective_tls_options("https", "example.com", opts);
        ASSERT_TRUE(tls.has_value());
        EXPECT_TRUE(tls->alpn_proto.empty());
    }
    {
        Options opts;
        opts.h2_runtime = nullptr;
        auto tls = effective_tls_options("https", "example.com", opts);
        ASSERT_TRUE(tls.has_value());
        EXPECT_TRUE(tls->alpn_proto.empty());
    }
    {
        Options opts;
        opts.version = HttpVersion::V2;
        opts.h2_runtime = rt;
        EXPECT_EQ(effective_tls_options("http", "example.com", opts).error().code, ErrorCode::UNSUPPORTED_PROTOCOL);
    }
    {
        Options opts;
        opts.version = HttpVersion::V2;
        opts.h2_runtime = nullptr;
        EXPECT_EQ(effective_tls_options("https", "example.com", opts).error().code, ErrorCode::UNSUPPORTED_PROTOCOL);
    }
}

TEST(H2Pool, ConcurrentExchanges_ShareOneMultiplexedConnection) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    std::vector<std::unique_ptr<InMemoryServerPeer>> owned_peers;
    std::vector<InMemoryServerPeer*> peers;
    std::vector<FakeH2Stream*> streams;
    std::vector<std::int32_t> held_ids;
    coro::Notification all_seen;

    auto factory = std::make_shared<ScriptedFactory>([&](const net::TlsOptions&) -> std::unique_ptr<net::Stream> {
        auto peer = InMemoryServerPeer::create(rt);
        auto* raw_peer = peer.get();
        raw_peer->set_on_request([&](InMemoryServerPeer& srv, const PeerRequest& req) {
            if (req_path(req) == "/warm") {
                srv.send_response(req.stream_id, ok_response("warm"));
                return;
            }
            held_ids.push_back(req.stream_id);
            if (held_ids.size() == 3U) {
                all_seen.notify();
            }
        });
        auto stream = std::make_unique<FakeH2Stream>(*raw_peer);
        peers.push_back(raw_peer);
        streams.push_back(stream.get());
        owned_peers.push_back(std::move(peer));
        return stream;
    });

    Options opts;
    opts.h2_runtime = rt;
    opts.factory = factory;
    ConnectionPool pool;
    coro::ManualClock clock;
    coro::Loop loop{clock};

    std::optional<std::expected<http::Response, http::Error>> r0;
    std::optional<std::expected<http::Response, http::Error>> r1;
    std::optional<std::expected<http::Response, http::Error>> r2;
    std::size_t active_snapshot = 0;

    coro::run(loop, [&]() -> coro::Task<void> {
        Request req;
        // Warm the pool so the H2 connection is established (cold-start dial
        // coalescing is deferred to Phase 2).
        auto warm = co_await http::exchange("https://127.0.0.1/warm", req, opts, &pool);
        EXPECT_TRUE(warm.has_value());
        held_ids.clear();
        co_await coro::with_nursery([&](coro::Nursery& nursery) -> coro::Task<void> {
            nursery.spawn(run_one_exchange("https://127.0.0.1/a", req, opts, &pool, r0));
            nursery.spawn(run_one_exchange("https://127.0.0.1/b", req, opts, &pool, r1));
            nursery.spawn(run_one_exchange("https://127.0.0.1/c", req, opts, &pool, r2));
            nursery.spawn(release_held_after_all_seen(all_seen, peers, streams, held_ids, active_snapshot, pool));
            co_return;
        });
    }());

    EXPECT_EQ(factory->tls_dials, 1);
    EXPECT_EQ(active_snapshot, 1U);
    EXPECT_EQ(pool.active_connection_count(), 0U);
    EXPECT_EQ(pool.idle_connection_count(), 1U);
    ASSERT_TRUE(r0.has_value() && r1.has_value() && r2.has_value());
    ASSERT_TRUE(r0->has_value() && r1->has_value() && r2->has_value());
    EXPECT_EQ((*r0)->status(), 200);
    EXPECT_EQ((*r1)->status(), 200);
    EXPECT_EQ((*r2)->status(), 200);
}

TEST(H2Pool, AlpnFallbackToHttp1_UsesH1ConnectionAndScalesParallel) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    std::vector<FakeH1Stream*> streams;
    auto factory = std::make_shared<ScriptedFactory>([&](const net::TlsOptions&) -> std::unique_ptr<net::Stream> {
        auto stream = std::make_unique<FakeH1Stream>(std::string{});
        streams.push_back(stream.get());
        return stream;
    });

    Options opts;
    opts.h2_runtime = rt;
    opts.factory = factory;
    ConnectionPool pool;
    coro::ManualClock clock;
    coro::Loop loop{clock};

    std::optional<std::expected<http::Response, http::Error>> r0;
    std::optional<std::expected<http::Response, http::Error>> r1;
    std::size_t active_snapshot = 0;

    coro::run(loop, [&]() -> coro::Task<void> {
        Request req;
        co_await coro::with_nursery([&](coro::Nursery& nursery) -> coro::Task<void> {
            nursery.spawn(run_one_exchange("https://127.0.0.1/1", req, opts, &pool, r0));
            nursery.spawn(run_one_exchange("https://127.0.0.1/2", req, opts, &pool, r1));
            nursery.spawn(release_h1_streams(streams, active_snapshot, pool));
            co_return;
        });
    }());
    EXPECT_EQ(factory->tls_dials, 2);
    EXPECT_EQ(active_snapshot, 2U);
    ASSERT_TRUE(r0.has_value() && r1.has_value());
    ASSERT_TRUE(r0->has_value() && r1->has_value());
    EXPECT_EQ((*r0)->text(), "ok");
    EXPECT_EQ((*r1)->text(), "ok");
}

TEST(H2Pool, PoolKeyIsolation_H2RuntimeVsNoRuntimeNeverMix) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    std::vector<std::unique_ptr<InMemoryServerPeer>> owned_peers;
    auto factory = std::make_shared<ScriptedFactory>([&](const net::TlsOptions& tls) -> std::unique_ptr<net::Stream> {
        if (!tls.alpn_proto.empty()) {
            auto peer = InMemoryServerPeer::create(rt);
            peer->set_on_request([](InMemoryServerPeer& srv, const PeerRequest& req) {
                srv.send_response(req.stream_id, ok_response("h2"));
            });
            auto stream = std::make_unique<FakeH2Stream>(*peer);
            owned_peers.push_back(std::move(peer));
            return stream;
        }
        return std::make_unique<FakeH1Stream>("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nh1");
    });

    Options h2_opts;
    h2_opts.h2_runtime = rt;
    h2_opts.factory = factory;

    Options h1_opts;
    h1_opts.h2_runtime = nullptr;
    h1_opts.factory = factory;

    ConnectionPool pool;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        auto r1 = co_await http::exchange("https://127.0.0.1/a", Request{}, h2_opts, &pool);
        auto r2 = co_await http::exchange("https://127.0.0.1/a", Request{}, h1_opts, &pool);
        EXPECT_TRUE(r1.has_value() && r1->text() == "h2");
        EXPECT_TRUE(r2.has_value() && r2->text() == "h1");
    }());

    EXPECT_EQ(factory->tls_dials, 2);
    EXPECT_EQ(pool.idle_connection_count(), 2U);
}

TEST(H2Pool, GoawayUnprocessed_RetriesNonReplaySafePostOnFreshConnection) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    int dial = 0;
    std::vector<std::unique_ptr<InMemoryServerPeer>> owned_peers;
    auto factory = std::make_shared<ScriptedFactory>([&](const net::TlsOptions&) -> std::unique_ptr<net::Stream> {
        auto peer = InMemoryServerPeer::create(rt);
        const int idx = ++dial;
        peer->set_on_request([idx](InMemoryServerPeer& srv, const PeerRequest& req) {
            if (idx == 1) {
                srv.send_goaway(0);
            } else {
                srv.send_response(req.stream_id, ok_response("retried-ok"));
            }
        });
        auto stream = std::make_unique<FakeH2Stream>(*peer);
        owned_peers.push_back(std::move(peer));
        return stream;
    });

    Options opts;
    opts.h2_runtime = rt;
    opts.factory = factory;
    ConnectionPool pool;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        Request post;
        post.method = Method::POST;
        post.replay_safe = false;
        post.set_body("mutation");
        auto res = co_await http::exchange("https://127.0.0.1/mutate", post, opts, &pool);
        EXPECT_TRUE(res.has_value());
        if (res.has_value()) {
            EXPECT_EQ(res->text(), "retried-ok");
        }
    }());

    EXPECT_EQ(factory->tls_dials, 2);
}

TEST(H2Pool, IdleTimeoutAndCloseWhileActive_DrainsMultiplexedConnection) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    std::vector<std::unique_ptr<InMemoryServerPeer>> owned_peers;
    std::vector<InMemoryServerPeer*> peers;
    std::vector<FakeH2Stream*> streams;
    coro::Notification req_seen;
    std::int32_t pending_stream = 0;

    auto factory = std::make_shared<ScriptedFactory>([&](const net::TlsOptions&) -> std::unique_ptr<net::Stream> {
        auto peer = InMemoryServerPeer::create(rt);
        auto* raw_peer = peer.get();
        raw_peer->set_on_request([&](InMemoryServerPeer& srv, const PeerRequest& req) {
            if (req_path(req) == "/hold") {
                pending_stream = req.stream_id;
                req_seen.notify();
            } else {
                srv.send_response(req.stream_id, ok_response("fast"));
            }
        });
        auto stream = std::make_unique<FakeH2Stream>(*raw_peer);
        peers.push_back(raw_peer);
        streams.push_back(stream.get());
        owned_peers.push_back(std::move(peer));
        return stream;
    });

    Options opts;
    opts.h2_runtime = rt;
    opts.factory = factory;
    ConnectionPool pool{PoolOptions{.max_idle_connections = 4, .idle_timeout = 30s}};
    coro::ManualClock clock;
    coro::Loop loop{clock};

    std::optional<std::expected<http::Response, http::Error>> held_resp;
    coro::run(loop, [&]() -> coro::Task<void> {
        auto r1 = co_await http::exchange("https://127.0.0.1/fast", Request{}, opts, &pool);
        EXPECT_TRUE(r1.has_value());
        EXPECT_EQ(factory->tls_dials, 1);

        clock.advance(29s);
        auto r2 = co_await http::exchange("https://127.0.0.1/fast", Request{}, opts, &pool);
        EXPECT_TRUE(r2.has_value());
        EXPECT_EQ(factory->tls_dials, 1);

        clock.advance(30s);
        auto r3 = co_await http::exchange("https://127.0.0.1/fast", Request{}, opts, &pool);
        EXPECT_TRUE(r3.has_value());
        EXPECT_EQ(factory->tls_dials, 2);

        co_await coro::with_nursery([&](coro::Nursery& nursery) -> coro::Task<void> {
            nursery.spawn(run_one_exchange("https://127.0.0.1/hold", Request{}, opts, &pool, held_resp));
            nursery.spawn(close_pool_while_active(req_seen, pool, peers[1], streams[1], pending_stream));
            co_return;
        });
    }());

    ASSERT_TRUE(held_resp.has_value() && held_resp->has_value());
    EXPECT_EQ((*held_resp)->text(), "drained");
    EXPECT_EQ(pool.active_connection_count(), 0U);
}

TEST(H2Pool, ExplicitV2_FailsClosedOnHttpOrH1Peer) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    auto factory = std::make_shared<ScriptedFactory>([](const net::TlsOptions&) -> std::unique_ptr<net::Stream> {
        return std::make_unique<FakeH1Stream>("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nh1");
    });

    Options opts;
    opts.version = HttpVersion::V2;
    opts.h2_runtime = rt;
    opts.factory = factory;
    ConnectionPool pool;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        auto http_res = co_await http::exchange("http://127.0.0.1/a", Request{}, opts, &pool);
        EXPECT_FALSE(http_res.has_value());
        EXPECT_EQ(http_res.error().code, ErrorCode::UNSUPPORTED_PROTOCOL);

        auto h1_res = co_await http::exchange("https://127.0.0.1/a", Request{}, opts, &pool);
        EXPECT_FALSE(h1_res.has_value());
        EXPECT_EQ(h1_res.error().code, ErrorCode::UNSUPPORTED_PROTOCOL);
    }());
}

TEST(H2Pool, UnpooledExchangeOverH2_SucceedsAndCloses) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    std::vector<std::unique_ptr<InMemoryServerPeer>> owned_peers;
    auto factory = std::make_shared<ScriptedFactory>([&](const net::TlsOptions&) -> std::unique_ptr<net::Stream> {
        auto peer = InMemoryServerPeer::create(rt);
        peer->set_on_request([](InMemoryServerPeer& srv, const PeerRequest& req) {
            srv.send_response(req.stream_id, ok_response("unpooled-h2"));
        });
        auto stream = std::make_unique<FakeH2Stream>(*peer);
        owned_peers.push_back(std::move(peer));
        return stream;
    });

    Options opts;
    opts.h2_runtime = rt;
    opts.factory = factory;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        auto res = co_await http::exchange("https://127.0.0.1/once", Request{}, opts, nullptr);
        EXPECT_TRUE(res.has_value());
        if (res.has_value()) {
            EXPECT_EQ(res->text(), "unpooled-h2");
        }
    }());
    EXPECT_EQ(factory->tls_dials, 1);
}

TEST(H2Pool, CancelledExchangeRefreshesIdleDeadlineAndExpiresAfterTimeout) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    std::vector<std::unique_ptr<InMemoryServerPeer>> owned_peers;
    auto factory = std::make_shared<ScriptedFactory>([&](const net::TlsOptions&) -> std::unique_ptr<net::Stream> {
        auto peer = InMemoryServerPeer::create(rt);
        peer->set_on_request([](InMemoryServerPeer& srv, const PeerRequest& req) {
            if (req_path(req) != "/hang") {
                srv.send_response(req.stream_id, ok_response("ok"));
            }
        });
        auto stream = std::make_unique<FakeH2Stream>(*peer);
        owned_peers.push_back(std::move(peer));
        return stream;
    });

    Options opts;
    opts.h2_runtime = rt;
    opts.factory = factory;
    ConnectionPool pool{PoolOptions{.max_idle_connections = 4, .idle_timeout = 30s}};
    coro::ManualClock clock;
    coro::Loop loop{clock};

    coro::run(loop, [&]() -> coro::Task<void> {
        Request req;
        // First exchange on a fresh H2 connection times out (cancelled); the
        // healthy connection returns to idle with a bounded deadline.
        const auto timed = co_await coro::with_timeout(
            5s, [&]() { return http::exchange("https://127.0.0.1/hang", req, opts, &pool); });
        EXPECT_TRUE(timed.timed_out);
        EXPECT_EQ(factory->tls_dials, 1);
        EXPECT_EQ(pool.active_connection_count(), 0U);
        EXPECT_EQ(pool.idle_connection_count(), 1U);

        // Before idle_timeout elapses, the connection is reused.
        clock.advance(29s);
        auto reused = co_await http::exchange("https://127.0.0.1/ok", req, opts, &pool);
        EXPECT_TRUE(reused.has_value());
        EXPECT_EQ(factory->tls_dials, 1);

        // Cancel again, then advance past idle_timeout: connection must expire.
        const auto timed2 = co_await coro::with_timeout(
            5s, [&]() { return http::exchange("https://127.0.0.1/hang", req, opts, &pool); });
        EXPECT_TRUE(timed2.timed_out);
        EXPECT_EQ(pool.idle_connection_count(), 1U);

        clock.advance(30s);
        auto redialed = co_await http::exchange("https://127.0.0.1/ok", req, opts, &pool);
        EXPECT_TRUE(redialed.has_value());
        EXPECT_EQ(factory->tls_dials, 2);
    }());
}

TEST(H2Pool, GoawayProcessedStreamFollowedByEof_DoesNotRetryNonReplaySafePost) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    std::vector<std::unique_ptr<InMemoryServerPeer>> owned_peers;
    auto factory = std::make_shared<ScriptedFactory>([&](const net::TlsOptions&) -> std::unique_ptr<net::Stream> {
        auto peer = InMemoryServerPeer::create(rt);
        auto stream = std::make_unique<FakeH2Stream>(*peer);
        auto* raw_stream = stream.get();
        peer->set_on_request([raw_stream](InMemoryServerPeer& srv, const PeerRequest& req) {
            // Peer claims it may have processed `req.stream_id`, then drops
            // the connection without responding (RFC 9113 §6.8).
            srv.send_goaway(req.stream_id);
            raw_stream->pull();
            raw_stream->inject_eof();
        });
        owned_peers.push_back(std::move(peer));
        return stream;
    });

    Options opts;
    opts.h2_runtime = rt;
    opts.factory = factory;
    ConnectionPool pool;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        Request post;
        post.method = Method::POST;
        post.replay_safe = false;
        post.set_body("mutation");
        auto res = co_await http::exchange("https://127.0.0.1/mutate", post, opts, &pool);
        EXPECT_FALSE(res.has_value());
        if (!res.has_value()) {
            EXPECT_EQ(res.error().code, ErrorCode::CONNECTION_LOST);
        }
    }());

    EXPECT_EQ(factory->tls_dials, 1);
}

TEST(H2Pool, AutoVersionNegotiatedH2WithoutStepStream_FailsClosedWithoutH1Fallback) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    int closed_count = 0;
    int write_count = 0;
    auto factory = std::make_shared<ScriptedFactory>([&](const net::TlsOptions&) -> std::unique_ptr<net::Stream> {
        return std::make_unique<NonStepAlpnH2Stream>(closed_count, write_count);
    });

    Options opts;
    opts.version = HttpVersion::AUTO;
    opts.h2_runtime = rt;
    opts.factory = factory;
    ConnectionPool pool;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        auto res = co_await http::exchange("https://127.0.0.1/a", Request{}, opts, &pool);
        EXPECT_FALSE(res.has_value());
        if (!res.has_value()) {
            EXPECT_EQ(res.error().code, ErrorCode::UNSUPPORTED_PROTOCOL);
        }
    }());

    EXPECT_EQ(closed_count, 1);
    EXPECT_EQ(write_count, 0);
}

}  // namespace
