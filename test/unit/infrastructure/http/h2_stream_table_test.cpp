//
// Zero-wall-clock unit tests for http::detail::H2StreamTable.
//

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include <gtest/gtest.h>

#include "coro/notification.hpp"
#include "coro/run.hpp"
#include "coro/task.hpp"
#include "infrastructure/http/error.h"
#include "infrastructure/http/h2/stream_table.h"
#include "infrastructure/http/protocol/types.h"

namespace {

using http::ErrorCode;
using http::HttpVersion;
using http::Limits;
using http::Method;
using http::detail::H2HeaderAction;
using http::detail::H2StreamCloseReason;
using http::detail::H2StreamTable;

std::span<const std::uint8_t> as_bytes(const std::string_view sv) {
    return {reinterpret_cast<const std::uint8_t*>(sv.data()), sv.size()};
}

TEST(H2StreamTable, CompleteResponseWithTrailers_ProducesV2RawResponse) {
    H2StreamTable table;
    ASSERT_TRUE(table.register_stream(1, Method::GET, Limits{}));
    EXPECT_TRUE(table.has_stream(1));
    EXPECT_FALSE(table.register_stream(1, Method::GET, Limits{}));
    EXPECT_FALSE(table.register_stream(0, Method::GET, Limits{}));

    EXPECT_EQ(table.on_begin_headers(1), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, ":status", "200"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, "content-type", "text/plain"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, "content-length", "5"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_headers_complete(1, false), H2HeaderAction::OK);
    EXPECT_EQ(table.on_data(1, as_bytes("hello")), H2HeaderAction::OK);

    EXPECT_EQ(table.on_begin_headers(1), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, "x-trailer", "done"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_headers_complete(1, true), H2HeaderAction::OK);
    table.on_stream_close(1, H2StreamCloseReason::NO_ERROR, 0);

    ASSERT_TRUE(table.is_completed(1));
    auto result = table.take_result(1);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->has_value());
    EXPECT_EQ((*result)->status, 200);
    EXPECT_EQ((*result)->framing.version, HttpVersion::V2);
    EXPECT_TRUE((*result)->framing.self_delimiting);
    EXPECT_EQ((*result)->body, "hello");
    EXPECT_EQ((*result)->trailers.find("x-trailer")->second, "done");
}

TEST(H2StreamTable, InterimResponses_AreDiscardedAnd101IsRejected) {
    H2StreamTable table;
    Limits limits;
    limits.max_interim_responses = 1;
    ASSERT_TRUE(table.register_stream(1, Method::GET, limits));

    EXPECT_EQ(table.on_begin_headers(1), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, ":status", "103"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, "link", "</a.css>; rel=preload"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_headers_complete(1, false), H2HeaderAction::OK);

    EXPECT_EQ(table.on_begin_headers(1), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, ":status", "200"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_headers_complete(1, true), H2HeaderAction::OK);
    table.on_stream_close(1, H2StreamCloseReason::NO_ERROR, 0);
    auto ok = table.take_result(1);
    ASSERT_TRUE(ok.has_value() && ok->has_value());
    EXPECT_EQ((*ok)->status, 200);
    EXPECT_TRUE((*ok)->headers.empty());

    ASSERT_TRUE(table.register_stream(3, Method::GET, limits));
    EXPECT_EQ(table.on_begin_headers(3), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(3, ":status", "101"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_headers_complete(3, false), H2HeaderAction::RESET_STREAM);
    auto bad101 = table.take_result(3);
    ASSERT_TRUE(bad101.has_value() && !bad101->has_value());
    EXPECT_EQ(bad101->error().error.code, ErrorCode::UNSUPPORTED_PROTOCOL);
}

TEST(H2StreamTable, HeaderAndBodyLimits_ResetOnlyOffendingStream) {
    H2StreamTable table;
    Limits limits;
    limits.max_header_bytes = 64;
    limits.max_body_bytes = 4;

    ASSERT_TRUE(table.register_stream(1, Method::GET, limits));
    EXPECT_EQ(table.on_begin_headers(1), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, ":status", "200"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, "x-big", "01234567890123456789"), H2HeaderAction::RESET_STREAM);
    auto hdr_err = table.take_result(1);
    ASSERT_TRUE(hdr_err.has_value() && !hdr_err->has_value());
    EXPECT_EQ(hdr_err->error().error.code, ErrorCode::HEADERS_TOO_LARGE);

    ASSERT_TRUE(table.register_stream(3, Method::GET, limits));
    EXPECT_EQ(table.on_begin_headers(3), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(3, ":status", "200"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_headers_complete(3, false), H2HeaderAction::OK);
    EXPECT_EQ(table.on_data(3, as_bytes("12345")), H2HeaderAction::RESET_STREAM);
    auto body_err = table.take_result(3);
    ASSERT_TRUE(body_err.has_value() && !body_err->has_value());
    EXPECT_EQ(body_err->error().error.code, ErrorCode::BODY_TOO_LARGE);
}

TEST(H2StreamTable, HeadWithLargeContentLength_SucceedsWithoutBody) {
    H2StreamTable table;
    Limits limits;
    limits.max_body_bytes = 4;
    ASSERT_TRUE(table.register_stream(1, Method::HEAD, limits));

    EXPECT_EQ(table.on_begin_headers(1), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, ":status", "200"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, "content-length", "1024"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_headers_complete(1, true), H2HeaderAction::OK);
    table.on_stream_close(1, H2StreamCloseReason::NO_ERROR, 0);

    auto res = table.take_result(1);
    ASSERT_TRUE(res.has_value() && res->has_value());
    EXPECT_EQ((*res)->status, 200);
    EXPECT_TRUE((*res)->body.empty());
}

TEST(H2StreamTable, ContentLengthMismatch_FailsOnClose) {
    H2StreamTable table;
    ASSERT_TRUE(table.register_stream(1, Method::GET, Limits{}));
    EXPECT_EQ(table.on_begin_headers(1), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, ":status", "200"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_header(1, "content-length", "10"), H2HeaderAction::OK);
    EXPECT_EQ(table.on_headers_complete(1, false), H2HeaderAction::OK);
    EXPECT_EQ(table.on_data(1, as_bytes("short")), H2HeaderAction::OK);
    table.on_stream_close(1, H2StreamCloseReason::NO_ERROR, 0);

    auto res = table.take_result(1);
    ASSERT_TRUE(res.has_value() && !res->has_value());
    EXPECT_EQ(res->error().error.code, ErrorCode::RESPONSE_PARSE_FAILED);
}

TEST(H2StreamTable, GoawayAndRefusedStream_MarkUnprocessedProperly) {
    H2StreamTable table;
    ASSERT_TRUE(table.register_stream(1, Method::POST, Limits{}));
    ASSERT_TRUE(table.register_stream(3, Method::POST, Limits{}));
    ASSERT_TRUE(table.register_stream(5, Method::POST, Limits{}));

    table.on_stream_close(1, H2StreamCloseReason::REFUSED_STREAM, 7);
    auto refused = table.take_result(1);
    ASSERT_TRUE(refused.has_value() && !refused->has_value());
    EXPECT_TRUE(refused->error().definitely_unprocessed);

    table.on_goaway(3);
    EXPECT_TRUE(table.goaway_received());
    EXPECT_EQ(table.goaway_last_stream_id(), 3);
    EXPECT_FALSE(table.is_completed(3));
    EXPECT_TRUE(table.is_completed(5));

    auto goaway_err = table.take_result(5);
    ASSERT_TRUE(goaway_err.has_value() && !goaway_err->has_value());
    EXPECT_TRUE(goaway_err->error().definitely_unprocessed);

    table.on_stream_close(3, H2StreamCloseReason::OTHER_ERROR, 2);
    auto other_err = table.take_result(3);
    ASSERT_TRUE(other_err.has_value() && !other_err->has_value());
    EXPECT_FALSE(other_err->error().definitely_unprocessed);
}

TEST(H2StreamTable, Waiter_FiresImmediatelyWhenDoneAndCanBeCleared) {
    H2StreamTable table;
    ASSERT_TRUE(table.register_stream(1, Method::GET, Limits{}));

    coro::Notification n1;
    table.set_waiter(1, &n1);
    table.clear_waiter(1, &n1);

    table.on_stream_close(1, H2StreamCloseReason::REFUSED_STREAM, 7);
    coro::Notification n2;
    table.set_waiter(1, &n2);

    bool woke = false;
    coro::run([&]() -> coro::Task<void> {
        co_await n2.wait();
        woke = true;
    }());
    EXPECT_TRUE(woke);
}

}  // namespace
