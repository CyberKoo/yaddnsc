//
// Zero-wall-clock unit tests for http::detail::H2Session wired back-to-back
// with an in-memory nghttp2 server session.
//

#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "infrastructure/http/h2/headers.h"
#include "infrastructure/http/h2/session.h"
#include "infrastructure/http/h2/stream_table.h"
#include "infrastructure/http/h2_runtime.h"
#include "infrastructure/http/protocol/wire.h"

#include "h2_test_peer.hpp"

namespace {

using http::ErrorCode;
using http::H2Runtime;
using http::Limits;
using http::Method;
using http::detail::H2Session;
using http::detail::H2StreamTable;
using http::protocol::build_h2_request_headers;
using http::protocol::WireRequest;
using test_h2::InMemoryServerPeer;
using test_h2::PeerRequest;
using test_h2::PeerResponse;

std::vector<std::uint8_t> drain_client(H2Session& client) {
    std::vector<std::uint8_t> out;
    for (;;) {
        auto chunk = client.next_outbound_chunk();
        EXPECT_TRUE(chunk.has_value());
        if (!chunk.has_value() || chunk->empty()) {
            break;
        }
        out.insert(out.end(), chunk->begin(), chunk->end());
    }
    return out;
}

void pump_both(H2Session& client, InMemoryServerPeer& server, const int rounds = 16) {
    for (int i = 0; i < rounds; ++i) {
        auto c2s = drain_client(client);
        auto s2c = server.flush();
        if (c2s.empty() && s2c.empty()) {
            break;
        }
        if (!c2s.empty()) {
            ASSERT_TRUE(server.receive(c2s));
        }
        if (!s2c.empty()) {
            ASSERT_TRUE(client.receive(s2c).has_value());
        }
    }
}

TEST(H2Session, RoundTripGetPostTrailersAndNoIndexFlag) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    auto server = InMemoryServerPeer::create(rt);
    ASSERT_NE(server, nullptr);

    H2StreamTable table;
    auto client_res = H2Session::create(rt, table);
    ASSERT_TRUE(client_res.has_value());
    auto& client = **client_res;

    server->set_on_request([](InMemoryServerPeer& peer, const PeerRequest& req) {
        if (req.stream_id == 1) {
            peer.send_response(req.stream_id, PeerResponse{
                                                  .status = "200",
                                                  .headers = {{"content-type", "text/plain"}},
                                                  .body = "pong",
                                                  .trailers = {{"x-end", "yes"}},
                                                  .defer_headers = false,
                                              });
        } else {
            peer.send_response(req.stream_id, PeerResponse{
                                                  .status = "201",
                                                  .headers = {{"content-type", "text/plain"}},
                                                  .body = "echo:" + req.body,
                                                  .trailers = {},
                                                  .defer_headers = false,
                                              });
        }
    });

    WireRequest get_req;
    get_req.method = Method::GET;
    get_req.target = "/ping";
    get_req.headers.emplace("Authorization", "Bearer top-secret");
    auto get_hdrs = build_h2_request_headers(get_req, "https", "example.com");
    ASSERT_TRUE(get_hdrs.has_value());

    WireRequest post_req;
    post_req.method = Method::POST;
    post_req.target = "/echo";
    post_req.body = "payload";
    auto post_hdrs = build_h2_request_headers(post_req, "https", "example.com");
    ASSERT_TRUE(post_hdrs.has_value());

    auto s1 = client.submit_request(*get_hdrs, get_req.body, get_req.method, Limits{});
    auto s3 = client.submit_request(*post_hdrs, post_req.body, post_req.method, Limits{});
    ASSERT_TRUE(s1.has_value() && s3.has_value());

    pump_both(client, *server);

    auto r1 = table.take_result(*s1);
    ASSERT_TRUE(r1.has_value() && r1->has_value());
    EXPECT_EQ((*r1)->status, 200);
    EXPECT_EQ((*r1)->body, "pong");
    EXPECT_EQ((*r1)->trailers.find("x-end")->second, "yes");

    auto r3 = table.take_result(*s3);
    ASSERT_TRUE(r3.has_value() && r3->has_value());
    EXPECT_EQ((*r3)->status, 201);
    EXPECT_EQ((*r3)->body, "echo:payload");

    // Verify Authorization was sent with NGHTTP2_NV_FLAG_NO_INDEX.
    ASSERT_GE(server->completed_requests().size(), 1U);
    const auto& first = server->completed_requests()[0];
    bool saw_auth = false;
    for (std::size_t i = 0; i < first.raw_headers.size(); ++i) {
        if (first.raw_headers[i].first == "authorization") {
            saw_auth = true;
            EXPECT_NE(first.header_flags[i] & NGHTTP2_NV_FLAG_NO_INDEX, 0);
        }
    }
    EXPECT_TRUE(saw_auth);
}

TEST(H2Session, OutOfOrderResponsesAndPerStreamLimitIsolation) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    auto server = InMemoryServerPeer::create(rt);
    ASSERT_NE(server, nullptr);

    H2StreamTable table;
    auto client_res = H2Session::create(rt, table);
    ASSERT_TRUE(client_res.has_value());
    auto& client = **client_res;

    WireRequest req;
    req.method = Method::GET;
    req.target = "/item";
    auto hdrs = build_h2_request_headers(req, "https", "example.com");
    ASSERT_TRUE(hdrs.has_value());

    Limits tiny_body;
    tiny_body.max_body_bytes = 3;
    auto s1 = client.submit_request(*hdrs, std::nullopt, Method::GET, tiny_body);
    auto s3 = client.submit_request(*hdrs, std::nullopt, Method::GET, Limits{});
    ASSERT_TRUE(s1.has_value() && s3.has_value());

    pump_both(client, *server, 4);
    // Respond to stream 3 first (healthy), then oversized body on stream 1.
    ASSERT_TRUE(server->send_response(
        *s3,
        PeerResponse{.status = "200", .headers = {}, .body = "ok-from-3", .trailers = {}, .defer_headers = false}));
    ASSERT_TRUE(server->send_response(
        *s1,
        PeerResponse{.status = "200", .headers = {}, .body = "way-too-big", .trailers = {}, .defer_headers = false}));
    pump_both(client, *server);

    auto r3 = table.take_result(*s3);
    ASSERT_TRUE(r3.has_value() && r3->has_value());
    EXPECT_EQ((*r3)->body, "ok-from-3");

    auto r1 = table.take_result(*s1);
    ASSERT_TRUE(r1.has_value() && !r1->has_value());
    EXPECT_EQ(r1->error().error.code, ErrorCode::BODY_TOO_LARGE);
    EXPECT_TRUE(client.is_healthy());
}

TEST(H2Session, GoawaySplitsProcessedAndUnprocessedAndCancelSendsRst) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    auto server = InMemoryServerPeer::create(rt);
    ASSERT_NE(server, nullptr);

    H2StreamTable table;
    auto client_res = H2Session::create(rt, table);
    ASSERT_TRUE(client_res.has_value());
    auto& client = **client_res;

    WireRequest req;
    req.method = Method::POST;
    req.target = "/op";
    auto hdrs = build_h2_request_headers(req, "https", "example.com");
    ASSERT_TRUE(hdrs.has_value());

    auto s1 = client.submit_request(*hdrs, std::nullopt, Method::POST, Limits{});
    auto s3 = client.submit_request(*hdrs, std::nullopt, Method::POST, Limits{});
    auto s5 = client.submit_request(*hdrs, std::nullopt, Method::POST, Limits{});
    ASSERT_TRUE(s1.has_value() && s3.has_value() && s5.has_value());

    pump_both(client, *server, 4);
    client.cancel_stream(*s1);
    ASSERT_TRUE(server->send_goaway(*s3));
    ASSERT_TRUE(server->send_response(
        *s3, PeerResponse{.status = "200", .headers = {}, .body = "done", .trailers = {}, .defer_headers = false}));
    pump_both(client, *server);

    EXPECT_TRUE(server->has_received_rst(*s1));
    auto r5 = table.take_result(*s5);
    ASSERT_TRUE(r5.has_value() && !r5->has_value());
    EXPECT_TRUE(r5->error().definitely_unprocessed);

    auto r3 = table.take_result(*s3);
    ASSERT_TRUE(r3.has_value() && r3->has_value());
    EXPECT_EQ((*r3)->body, "done");
    EXPECT_FALSE(client.is_healthy());
}

TEST(H2Session, CancelStreamWithPendingRequestBody_KeepsBodyAliveUntilStreamClose) {
    auto rt = H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    auto server = InMemoryServerPeer::create(rt);
    ASSERT_NE(server, nullptr);
    server->set_on_request([](InMemoryServerPeer& peer, const PeerRequest& req) {
        peer.send_response(req.stream_id, PeerResponse{.status = "200",
                                                       .headers = {},
                                                       .body = "ok:" + std::to_string(req.stream_id),
                                                       .trailers = {},
                                                       .defer_headers = false});
    });

    H2StreamTable table;
    auto client_res = H2Session::create(rt, table);
    ASSERT_TRUE(client_res.has_value());
    auto& client = **client_res;

    WireRequest post_req;
    post_req.method = Method::POST;
    post_req.target = "/upload";
    post_req.body = std::string(128U * 1024U, 'x');
    auto post_hdrs = build_h2_request_headers(post_req, "https", "example.com");
    ASSERT_TRUE(post_hdrs.has_value());

    WireRequest get_req;
    get_req.method = Method::GET;
    get_req.target = "/after";
    auto get_hdrs = build_h2_request_headers(get_req, "https", "example.com");
    ASSERT_TRUE(get_hdrs.has_value());

    auto s1 = client.submit_request(*post_hdrs, post_req.body, post_req.method, Limits{});
    ASSERT_TRUE(s1.has_value());

    // Flush the preface, SETTINGS, HEADERS, and the initial flow-control window
    // of DATA (~64 KiB) so stream 1 is open on the peer with ~64 KiB of body
    // still pending in `request_bodies_`, then cancel before the stream closes.
    auto initial_bytes = drain_client(client);
    ASSERT_FALSE(initial_bytes.empty());
    ASSERT_TRUE(server->receive(initial_bytes));

    client.cancel_stream(*s1);
    table.erase_stream(*s1);

    auto s3 = client.submit_request(*get_hdrs, std::nullopt, get_req.method, Limits{});
    ASSERT_TRUE(s3.has_value());

    pump_both(client, *server, 32);

    EXPECT_TRUE(server->has_received_rst(*s1));
    auto r3 = table.take_result(*s3);
    ASSERT_TRUE(r3.has_value() && r3->has_value());
    EXPECT_EQ((*r3)->body, "ok:" + std::to_string(*s3));
    EXPECT_TRUE(client.is_healthy());
}

}  // namespace
