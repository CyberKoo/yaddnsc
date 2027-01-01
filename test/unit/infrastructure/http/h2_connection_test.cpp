//
// Zero-wall-clock unit tests for http::detail::H2IoPump and H2Connection
// using coro::ManualClock and an in-memory FakeH2StepStream.
//

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "coro/coro.h"
#include "infrastructure/http/h2/connection.h"
#include "infrastructure/http/h2_runtime.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/network/transport/step_stream.h"
#include "infrastructure/network/transport/stream.h"

#include "h2_test_peer.hpp"

namespace {

using http::H2Runtime;
using http::Method;
using http::Options;
using http::detail::H2Connection;
using http::protocol::WireRequest;
using test_h2::InMemoryServerPeer;
using test_h2::PeerRequest;
using test_h2::PeerResponse;

class FakeH2StepStream final : public net::Stream, public net::StepStream {
public:
    explicit FakeH2StepStream(InMemoryServerPeer& peer) : peer_(peer) {}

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
        wake();
    }

    net::StepResult try_read(std::span<std::uint8_t> buf) noexcept override {
        if (!connected_) {
            return {net::StepStatus::CONNECTION_FAILED, 0};
        }
        if (inbound_offset_ < inbound_.size()) {
            const std::size_t n = std::min(buf.size(), inbound_.size() - inbound_offset_);
            std::memcpy(buf.data(), inbound_.data() + inbound_offset_, n);
            inbound_offset_ += n;
            if (inbound_offset_ == inbound_.size()) {
                inbound_.clear();
                inbound_offset_ = 0;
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
        if (bytes_written_ >= block_after_bytes_ && want_write_count_ > 0) {
            if (!last_blocked_ptr_.has_value()) {
                last_blocked_ptr_ = data.data();
                last_blocked_len_ = data.size();
            } else {
                EXPECT_EQ(data.data(), *last_blocked_ptr_);
                EXPECT_EQ(data.size(), last_blocked_len_);
            }
            --want_write_count_;
            if (want_write_count_ == 0) {
                last_blocked_ptr_.reset();
                last_blocked_len_ = 0;
            }
            return {net::StepStatus::WANT_WRITE, 0};
        }

        const std::vector<std::uint8_t> slice(data.data(), data.data() + data.size());
        if (!peer_.receive(slice)) {
            return {net::StepStatus::CONNECTION_FAILED, 0};
        }
        pull_from_peer();
        bytes_written_ += data.size();
        return {net::StepStatus::OK, data.size()};
    }

    coro::Task<std::expected<void, net::IoError>> wait_ready(const bool want_read, const bool want_write) override {
        last_wait_read_ = want_read;
        last_wait_write_ = want_write;
        ++wait_calls_;
        if (wait_entered_) {
            wait_entered_->notify();
        }
        if (want_write && write_ready_immediately_) {
            co_return {};
        }
        if (want_read && (inbound_offset_ < inbound_.size() || eof_pending_)) {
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

    void pull_from_peer() {
        auto out = peer_.flush();
        if (!out.empty()) {
            inbound_.insert(inbound_.end(), out.begin(), out.end());
            wake();
        }
    }

    void stage_from_peer_silently() {
        auto out = peer_.flush();
        if (!out.empty()) {
            inbound_.insert(inbound_.end(), out.begin(), out.end());
        }
    }

    void inject_eof() {
        eof_pending_ = true;
        wake();
    }

    void wake() noexcept { ready_.notify(); }

    void block_writes(const int times) { want_write_count_ = times; }

    void block_writes_after_bytes(const std::size_t bytes_threshold, const int block_times) {
        block_after_bytes_ = bytes_threshold;
        want_write_count_ = block_times;
    }

    void set_write_ready_immediately(const bool ready) { write_ready_immediately_ = ready; }

    void set_wait_entered(coro::Notification* note) { wait_entered_ = note; }

    [[nodiscard]] bool last_wait_write() const noexcept { return last_wait_write_; }

private:
    InMemoryServerPeer& peer_;
    bool connected_{true};
    bool eof_pending_{false};
    std::vector<std::uint8_t> inbound_;
    std::size_t inbound_offset_{0};

    std::size_t bytes_written_{0};
    std::size_t block_after_bytes_{0};
    int want_write_count_{0};
    std::optional<const std::uint8_t*> last_blocked_ptr_;
    std::size_t last_blocked_len_{0};
    bool write_ready_immediately_{true};

    int wait_calls_{0};
    bool last_wait_read_{false};
    bool last_wait_write_{false};
    coro::Notification* wait_entered_{nullptr};
    coro::Notification ready_;
};

coro::Task<void> run_exchange_record(H2Connection& conn, const WireRequest& req, const Options& opts,
                                     std::string& out_body, std::vector<int>& order, const int id) {
    auto lease = conn.acquire_lease();
    auto res = co_await conn.exchange(req, opts, false, false);
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
        out_body = res->body;
    }
    order.push_back(id);
}

coro::Task<void> run_exchange_timeout(H2Connection& conn, const WireRequest& req, const Options& opts,
                                      bool& timed_out) {
    auto lease = conn.acquire_lease();
    const auto outcome =
        co_await coro::with_timeout(std::chrono::seconds{5}, [&]() { return conn.exchange(req, opts, false, false); });
    timed_out = outcome.timed_out;
}

coro::Task<void> run_exchange_body(H2Connection& conn, const WireRequest& req, const Options& opts,
                                   std::string& out_body) {
    auto lease = conn.acquire_lease();
    auto res = co_await conn.exchange(req, opts, false, false);
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
        out_body = res->body;
    }
}

coro::Task<void> run_timeout_driver(coro::Notification& both_received, coro::Notification& hang_rst_received,
                                    InMemoryServerPeer& peer, FakeH2StepStream& raw_stream,
                                    const std::int32_t& hang_stream_id, const std::int32_t& ok_stream_id) {
    co_await both_received.wait();
    co_await coro::sleep_for(std::chrono::seconds{5});
    co_await hang_rst_received.wait();
    EXPECT_TRUE(peer.has_received_rst(hang_stream_id));
    EXPECT_GT(ok_stream_id, 0);
    EXPECT_TRUE(peer.send_response(
        ok_stream_id,
        PeerResponse{.status = "200", .headers = {}, .body = "sibling-ok", .trailers = {}, .defer_headers = false}));
    raw_stream.pull_from_peer();
}

coro::Task<void> run_exchange_and_release_held(H2Connection& conn, const WireRequest& req, const Options& opts,
                                               std::string& out_body, std::vector<int>& order, const int id,
                                               InMemoryServerPeer& peer, FakeH2StepStream& raw_stream,
                                               const std::int32_t& held_stream) {
    auto lease = conn.acquire_lease();
    auto res = co_await conn.exchange(req, opts, false, false);
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
        out_body = res->body;
    }
    order.push_back(id);
    if (held_stream > 0) {
        EXPECT_TRUE(peer.send_response(
            held_stream,
            PeerResponse{
                .status = "200", .headers = {}, .body = "first-last", .trailers = {}, .defer_headers = false}));
        raw_stream.pull_from_peer();
    }
}

TEST(H2Connection, MultiplexedOutOfOrderAndWantWriteBufferStability) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    auto peer = InMemoryServerPeer::create(rt);
    ASSERT_NE(peer, nullptr);

    auto stream = std::make_unique<FakeH2StepStream>(*peer);
    auto* raw_stream = stream.get();
    raw_stream->block_writes(2);

    std::int32_t held_stream = 0;
    peer->set_on_request([&](InMemoryServerPeer& srv, const PeerRequest& req) {
        const auto path_it = req.headers.find(":path");
        const std::string_view path = (path_it != req.headers.end()) ? std::string_view(path_it->second) : "";
        if (path == "/slow") {
            held_stream = req.stream_id;  // Hold response until /fast finishes.
        } else {
            srv.send_response(
                req.stream_id,
                PeerResponse{
                    .status = "200", .headers = {}, .body = "second-first", .trailers = {}, .defer_headers = false});
        }
    });

    auto conn_res = H2Connection::create(std::move(stream), nullptr, rt, "https", "example.com");
    ASSERT_TRUE(conn_res.has_value());
    auto& conn = **conn_res;

    coro::ManualClock clock;
    coro::Loop loop{clock};
    std::string body1;
    std::string body2;
    std::vector<int> finish_order;

    coro::run(loop, [&]() -> coro::Task<void> {
        WireRequest r1{.method = Method::GET, .target = "/slow"};
        WireRequest r2{.method = Method::GET, .target = "/fast"};
        Options opts;

        co_await coro::with_nursery([&](coro::Nursery& nursery) -> coro::Task<void> {
            nursery.spawn(run_exchange_record(conn, r1, opts, body1, finish_order, 1));
            nursery.spawn(
                run_exchange_and_release_held(conn, r2, opts, body2, finish_order, 2, *peer, *raw_stream, held_stream));
            co_return;
        });
    }());

    EXPECT_EQ(body1, "first-last");
    EXPECT_EQ(body2, "second-first");
    EXPECT_EQ(finish_order.size(), 2U);
    EXPECT_EQ(finish_order[0], 2);
    EXPECT_EQ(finish_order[1], 1);
    EXPECT_TRUE(conn.is_multiplexed());
}

TEST(H2Connection, TimeoutCancelsOnlyTimedOutLeaderAndSiblingCompletes) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    auto peer = InMemoryServerPeer::create(rt);
    ASSERT_NE(peer, nullptr);

    auto stream = std::make_unique<FakeH2StepStream>(*peer);
    auto* raw_stream = stream.get();
    coro::Notification both_received;
    coro::Notification hang_rst_received;
    std::int32_t hang_stream_id = 0;
    std::int32_t ok_stream_id = 0;

    peer->set_on_request([&](InMemoryServerPeer&, const PeerRequest& req) {
        const auto path_it = req.headers.find(":path");
        const std::string_view path = (path_it != req.headers.end()) ? std::string_view(path_it->second) : "";
        if (path == "/hang") {
            hang_stream_id = req.stream_id;
        } else if (path == "/ok") {
            ok_stream_id = req.stream_id;
        }
        if (hang_stream_id > 0 && ok_stream_id > 0) {
            both_received.notify();
        }
    });
    peer->set_on_rst([&](const std::int32_t stream_id) {
        if (hang_stream_id > 0 && stream_id == hang_stream_id) {
            hang_rst_received.notify();
        }
    });

    auto conn_res = H2Connection::create(std::move(stream), nullptr, rt, "https", "example.com");
    ASSERT_TRUE(conn_res.has_value());
    auto& conn = **conn_res;

    coro::ManualClock clock;
    coro::Loop loop{clock};
    bool s1_timed_out = false;
    std::string s2_body;

    coro::run(loop, [&]() -> coro::Task<void> {
        Options opts;
        WireRequest r1{.method = Method::GET, .target = "/hang"};
        WireRequest r2{.method = Method::GET, .target = "/ok"};
        co_await coro::with_nursery([&](coro::Nursery& nursery) -> coro::Task<void> {
            nursery.spawn(run_exchange_timeout(conn, r1, opts, s1_timed_out));
            nursery.spawn(run_exchange_body(conn, r2, opts, s2_body));
            nursery.spawn(
                run_timeout_driver(both_received, hang_rst_received, *peer, *raw_stream, hang_stream_id, ok_stream_id));
            co_return;
        });
    }());

    EXPECT_TRUE(s1_timed_out);
    EXPECT_EQ(s2_body, "sibling-ok");
    EXPECT_TRUE(conn.can_accept_exchange());
}

TEST(H2Connection, ReusedProbeDetectsIdleGoawayAndEofAsUnprocessed) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }

    // Case 1: idle GOAWAY.
    {
        auto peer = InMemoryServerPeer::create(rt);
        ASSERT_NE(peer, nullptr);
        auto stream = std::make_unique<FakeH2StepStream>(*peer);
        auto* raw_stream = stream.get();
        auto conn_res = H2Connection::create(std::move(stream), nullptr, rt, "https", "example.com");
        ASSERT_TRUE(conn_res.has_value());
        auto& conn = **conn_res;

        ASSERT_TRUE(peer->send_goaway(0));
        raw_stream->pull_from_peer();

        coro::ManualClock clock;
        coro::Loop loop{clock};
        coro::run(loop, [&]() -> coro::Task<void> {
            auto lease = conn.acquire_lease();
            WireRequest req{.method = Method::POST, .target = "/retryable"};
            auto res = co_await conn.exchange(req, Options{}, false, /*reused=*/true);
            EXPECT_FALSE(res.has_value());
            EXPECT_TRUE(res.error().definitely_unprocessed);
            EXPECT_TRUE(peer->completed_requests().empty());
        }());
        EXPECT_FALSE(conn.can_accept_exchange());
    }

    // Case 2: idle EOF.
    {
        auto peer = InMemoryServerPeer::create(rt);
        ASSERT_NE(peer, nullptr);
        auto stream = std::make_unique<FakeH2StepStream>(*peer);
        auto* raw_stream = stream.get();
        auto conn_res = H2Connection::create(std::move(stream), nullptr, rt, "https", "example.com");
        ASSERT_TRUE(conn_res.has_value());
        auto& conn = **conn_res;

        raw_stream->inject_eof();

        coro::ManualClock clock;
        coro::Loop loop{clock};
        coro::run(loop, [&]() -> coro::Task<void> {
            auto lease = conn.acquire_lease();
            WireRequest req{.method = Method::POST, .target = "/retryable"};
            auto res = co_await conn.exchange(req, Options{}, false, /*reused=*/true);
            EXPECT_FALSE(res.has_value());
            EXPECT_TRUE(res.error().definitely_unprocessed);
        }());
    }
}

TEST(H2Connection, IdleDeadlineAndDeferredCloseRespectActiveLeases) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    auto peer = InMemoryServerPeer::create(rt);
    ASSERT_NE(peer, nullptr);
    peer->set_on_request([](InMemoryServerPeer& srv, const PeerRequest& req) {
        srv.send_response(
            req.stream_id,
            PeerResponse{.status = "200", .headers = {}, .body = "ok", .trailers = {}, .defer_headers = false});
    });

    auto stream = std::make_unique<FakeH2StepStream>(*peer);
    auto conn_res =
        H2Connection::create(std::move(stream), nullptr, rt, "https", "example.com", std::chrono::seconds{30});
    ASSERT_TRUE(conn_res.has_value());
    auto& conn = **conn_res;

    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        {
            auto lease = conn.acquire_lease();
            EXPECT_FALSE(conn.idle_deadline().has_value());
            WireRequest req{.method = Method::GET, .target = "/ok"};
            auto res = co_await conn.exchange(req, Options{}, false, false);
            EXPECT_TRUE(res.has_value());
            EXPECT_FALSE(conn.idle_deadline().has_value());
            EXPECT_FALSE(conn.expired(clock.now() + std::chrono::seconds{60}));
        }
        EXPECT_TRUE(conn.idle_deadline().has_value());
        EXPECT_FALSE(conn.expired(clock.now() + std::chrono::seconds{29}));
        EXPECT_TRUE(conn.expired(clock.now() + std::chrono::seconds{30}));

        auto lease = conn.acquire_lease();
        conn.close();
        EXPECT_FALSE(conn.can_accept_exchange());
    }());
    EXPECT_FALSE(conn.can_accept_exchange());
}

coro::Task<void> run_probe_completing_leader_with_goaway(coro::Notification& leader_wait_entered,
                                                         const std::int32_t& leader_stream_id, InMemoryServerPeer& peer,
                                                         FakeH2StepStream& raw_stream, H2Connection& conn,
                                                         const WireRequest& probe_req, const Options& opts,
                                                         bool& probe_unprocessed) {
    co_await leader_wait_entered.wait();
    EXPECT_GT(leader_stream_id, 0);
    // Stage both the leader's response and a GOAWAY without waking
    // the socket wait, so only the second exchange's probe drains it.
    EXPECT_TRUE(peer.send_response(
        leader_stream_id,
        PeerResponse{.status = "200", .headers = {}, .body = "from-probe", .trailers = {}, .defer_headers = false}));
    EXPECT_TRUE(peer.send_goaway(leader_stream_id));
    raw_stream.stage_from_peer_silently();

    auto lease = conn.acquire_lease();
    auto res = co_await conn.exchange(probe_req, opts, false, /*reused=*/true);
    EXPECT_FALSE(res.has_value());
    if (!res.has_value()) {
        probe_unprocessed = res.error().definitely_unprocessed;
    }
}

coro::Task<void> run_probe_completing_write_waiting_leader(coro::Notification& leader_wait_entered,
                                                           InMemoryServerPeer& peer, FakeH2StepStream& raw_stream,
                                                           H2Connection& conn, const WireRequest& second_req,
                                                           const Options& opts, bool& leader_was_waiting_write,
                                                           bool& second_done) {
    co_await leader_wait_entered.wait();
    leader_was_waiting_write = raw_stream.last_wait_write();
    // Server answers stream 1 early while leader is parked on WANT_WRITE,
    // staged silently so only the second exchange's probe drains it.
    EXPECT_TRUE(peer.send_response(
        1, PeerResponse{
               .status = "200", .headers = {}, .body = "woken-under-write", .trailers = {}, .defer_headers = false}));
    EXPECT_TRUE(peer.send_goaway(1));
    raw_stream.stage_from_peer_silently();

    auto lease = conn.acquire_lease();
    auto res = co_await conn.exchange(second_req, opts, false, /*reused=*/true);
    second_done = !res.has_value() && res.error().definitely_unprocessed;
}

TEST(H2Connection, ProbeCompletingLeaderStreamWithGoawayWakesParkedLeader) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    auto peer = InMemoryServerPeer::create(rt);
    ASSERT_NE(peer, nullptr);

    auto stream = std::make_unique<FakeH2StepStream>(*peer);
    auto* raw_stream = stream.get();
    coro::Notification leader_wait_entered;
    raw_stream->set_wait_entered(&leader_wait_entered);

    std::int32_t leader_stream_id = 0;
    peer->set_on_request([&](InMemoryServerPeer&, const PeerRequest& req) { leader_stream_id = req.stream_id; });

    auto conn_res = H2Connection::create(std::move(stream), nullptr, rt, "https", "example.com");
    ASSERT_TRUE(conn_res.has_value());
    auto& conn = **conn_res;

    coro::ManualClock clock;
    coro::Loop loop{clock};
    std::string leader_body;
    bool probe_unprocessed = false;

    coro::run(loop, [&]() -> coro::Task<void> {
        Options opts;
        WireRequest leader_req{.method = Method::GET, .target = "/slow"};
        WireRequest probe_req{.method = Method::GET, .target = "/probe"};

        co_await coro::with_nursery([&](coro::Nursery& nursery) -> coro::Task<void> {
            nursery.spawn(run_exchange_body(conn, leader_req, opts, leader_body));
            nursery.spawn(run_probe_completing_leader_with_goaway(
                leader_wait_entered, leader_stream_id, *peer, *raw_stream, conn, probe_req, opts, probe_unprocessed));
            co_return;
        });
    }());

    EXPECT_TRUE(probe_unprocessed);
    EXPECT_EQ(leader_body, "from-probe");
    EXPECT_FALSE(conn.can_accept_exchange());
}

TEST(H2Connection, ProbeCompletingWriteWaitingLeaderStreamWakesParkedLeader) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    auto peer = InMemoryServerPeer::create(rt);
    ASSERT_NE(peer, nullptr);

    auto stream = std::make_unique<FakeH2StepStream>(*peer);
    auto* raw_stream = stream.get();
    coro::Notification leader_wait_entered;
    raw_stream->set_wait_entered(&leader_wait_entered);
    // Allow client preface, SETTINGS, WINDOW_UPDATE, and HEADERS through so
    // the peer opens stream 1, then return WANT_WRITE on the remaining upload
    // bytes so the leader genuinely parks with want_write=true.
    raw_stream->set_write_ready_immediately(false);
    raw_stream->block_writes_after_bytes(/*bytes_threshold=*/128U, /*block_times=*/100);

    auto conn_res = H2Connection::create(std::move(stream), nullptr, rt, "https", "example.com");
    ASSERT_TRUE(conn_res.has_value());
    auto& conn = **conn_res;

    coro::ManualClock clock;
    coro::Loop loop{clock};
    std::string leader_body;
    bool leader_was_waiting_write = false;
    bool second_done = false;

    coro::run(loop, [&]() -> coro::Task<void> {
        Options opts;
        WireRequest leader_req{.method = Method::POST, .target = "/upload"};
        leader_req.body = std::string(32U * 1024U, 'a');
        WireRequest second_req{.method = Method::GET, .target = "/second"};

        co_await coro::with_nursery([&](coro::Nursery& nursery) -> coro::Task<void> {
            nursery.spawn(run_exchange_body(conn, leader_req, opts, leader_body));
            nursery.spawn(run_probe_completing_write_waiting_leader(leader_wait_entered, *peer, *raw_stream, conn,
                                                                    second_req, opts, leader_was_waiting_write,
                                                                    second_done));
            co_return;
        });
    }());

    EXPECT_TRUE(leader_was_waiting_write);
    EXPECT_TRUE(second_done);
    EXPECT_EQ(leader_body, "woken-under-write");
}

}  // namespace
