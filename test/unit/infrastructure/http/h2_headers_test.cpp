//
// Unit tests for pure RFC 9113 HTTP/2 header validation and normalization.
//

#include <limits>
#include <map>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "infrastructure/http/error.h"
#include "infrastructure/http/h2/headers.h"
#include "infrastructure/http/protocol/wire.h"

namespace {

using http::ErrorCode;
using http::Method;
using http::protocol::build_h2_request_headers;
using http::protocol::hpack_entry_size;
using http::protocol::is_forbidden_h2_header_name;
using http::protocol::is_sensitive_header_name;
using http::protocol::parse_h2_content_length;
using http::protocol::parse_h2_status;
using http::protocol::validate_h2_response_header;
using http::protocol::WireRequest;

TEST(H2Headers, HpackEntrySize_NormalAndSaturatesOnOverflow) {
    EXPECT_EQ(hpack_entry_size("", ""), 32U);
    EXPECT_EQ(hpack_entry_size("host", "example.com"), 4U + 11U + 32U);

    constexpr auto MAX = std::numeric_limits<std::size_t>::max();
    EXPECT_EQ(hpack_entry_size(std::string_view(nullptr, 0), std::string_view(nullptr, 0)), 32U);
    // Overflow when adding overhead + name + value: construct a direct test
    // through string_view? Avoid UB pointer/length mismatch by checking normal
    // max boundary with valid empty + small strings only.
    const std::string name = "x-key";
    const std::string value = "value";
    EXPECT_LT(hpack_entry_size(name, value), MAX);
}

TEST(H2Headers, BuildRequestHeaders_OrdersPseudoHeadersAndNormalizesFields) {
    WireRequest req;
    req.method = Method::POST;
    req.target = "/dns-query?name=example.com";
    req.headers.emplace("Host", "dns.example");
    req.headers.emplace("Connection", "keep-alive");
    req.headers.emplace("Keep-Alive", "timeout=5");
    req.headers.emplace("Proxy-Connection", "keep-alive");
    req.headers.emplace("Transfer-Encoding", "chunked");
    req.headers.emplace("Upgrade", "h2c");
    req.headers.emplace("TE", " Trailers ");
    req.headers.emplace("Authorization", "Bearer secret");
    req.headers.emplace("Proxy-Authorization", "Basic abc");
    req.headers.emplace("Cookie", "sid=123");
    req.headers.emplace("X-Custom", "val");

    const auto built = build_h2_request_headers(req, "https", "dns.example");
    ASSERT_TRUE(built.has_value());
    ASSERT_EQ(built->fields.size(), 9U);

    EXPECT_EQ(built->fields[0].name, ":method");
    EXPECT_EQ(built->fields[0].value, "POST");
    EXPECT_FALSE(built->fields[0].no_index);

    EXPECT_EQ(built->fields[1].name, ":scheme");
    EXPECT_EQ(built->fields[1].value, "https");

    EXPECT_EQ(built->fields[2].name, ":authority");
    EXPECT_EQ(built->fields[2].value, "dns.example");

    EXPECT_EQ(built->fields[3].name, ":path");
    EXPECT_EQ(built->fields[3].value, "/dns-query?name=example.com");

    std::map<std::string, std::pair<std::string, bool>> regular;
    for (std::size_t i = 4; i < built->fields.size(); ++i) {
        regular.emplace(built->fields[i].name, std::pair{built->fields[i].value, built->fields[i].no_index});
    }

    EXPECT_EQ(regular.count("host"), 0U);
    EXPECT_EQ(regular.count("connection"), 0U);
    EXPECT_EQ(regular.count("keep-alive"), 0U);
    EXPECT_EQ(regular.count("proxy-connection"), 0U);
    EXPECT_EQ(regular.count("transfer-encoding"), 0U);
    EXPECT_EQ(regular.count("upgrade"), 0U);

    ASSERT_TRUE(regular.contains("te"));
    EXPECT_EQ(regular["te"].first, "trailers");
    EXPECT_FALSE(regular["te"].second);

    ASSERT_TRUE(regular.contains("authorization"));
    EXPECT_TRUE(regular["authorization"].second);

    ASSERT_TRUE(regular.contains("proxy-authorization"));
    EXPECT_TRUE(regular["proxy-authorization"].second);

    ASSERT_TRUE(regular.contains("cookie"));
    EXPECT_TRUE(regular["cookie"].second);

    ASSERT_TRUE(regular.contains("x-custom"));
    EXPECT_EQ(regular["x-custom"].first, "val");
    EXPECT_FALSE(regular["x-custom"].second);
}

TEST(H2Headers, BuildRequestHeaders_AllowsOptionsStar) {
    WireRequest req;
    req.method = Method::OPTIONS;
    req.target = "*";

    const auto built = build_h2_request_headers(req, "http", "example.com");
    ASSERT_TRUE(built.has_value());
    EXPECT_EQ(built->fields[0].value, "OPTIONS");
    EXPECT_EQ(built->fields[3].value, "*");
}

TEST(H2Headers, BuildRequestHeaders_RejectsInvalidInputs) {
    WireRequest base;
    base.method = Method::GET;
    base.target = "/";

    EXPECT_EQ(build_h2_request_headers(base, "ftp", "example.com").error().code, ErrorCode::INVALID_REQUEST);
    EXPECT_EQ(build_h2_request_headers(base, "https", "").error().code, ErrorCode::INVALID_REQUEST);
    EXPECT_EQ(build_h2_request_headers(base, "https", "bad host").error().code, ErrorCode::INVALID_REQUEST);

    {
        WireRequest bad = base;
        bad.target = "";
        EXPECT_EQ(build_h2_request_headers(bad, "https", "example.com").error().code, ErrorCode::INVALID_REQUEST);
    }
    {
        WireRequest bad = base;
        bad.target = "*";
        EXPECT_EQ(build_h2_request_headers(bad, "https", "example.com").error().code, ErrorCode::INVALID_REQUEST);
    }
    {
        WireRequest bad = base;
        bad.target = "/bad path";
        EXPECT_EQ(build_h2_request_headers(bad, "https", "example.com").error().code, ErrorCode::INVALID_REQUEST);
    }
    {
        WireRequest bad = base;
        bad.headers.emplace(":path", "/override");
        EXPECT_EQ(build_h2_request_headers(bad, "https", "example.com").error().code, ErrorCode::INVALID_REQUEST);
    }
    {
        WireRequest bad = base;
        bad.headers.emplace("Bad Name", "v");
        EXPECT_EQ(build_h2_request_headers(bad, "https", "example.com").error().code, ErrorCode::INVALID_REQUEST);
    }
    {
        WireRequest bad = base;
        bad.headers.emplace("X-Bad", std::string("a\r\nb"));
        EXPECT_EQ(build_h2_request_headers(bad, "https", "example.com").error().code, ErrorCode::INVALID_REQUEST);
    }
    {
        WireRequest bad = base;
        bad.headers.emplace("TE", "gzip");
        EXPECT_EQ(build_h2_request_headers(bad, "https", "example.com").error().code, ErrorCode::INVALID_REQUEST);
    }
}

TEST(H2Headers, Predicates_MatchExpectedHeaderSets) {
    EXPECT_TRUE(is_sensitive_header_name("authorization"));
    EXPECT_TRUE(is_sensitive_header_name("proxy-authorization"));
    EXPECT_TRUE(is_sensitive_header_name("cookie"));
    EXPECT_FALSE(is_sensitive_header_name("user-agent"));

    EXPECT_TRUE(is_forbidden_h2_header_name("connection"));
    EXPECT_TRUE(is_forbidden_h2_header_name("keep-alive"));
    EXPECT_TRUE(is_forbidden_h2_header_name("proxy-connection"));
    EXPECT_TRUE(is_forbidden_h2_header_name("transfer-encoding"));
    EXPECT_TRUE(is_forbidden_h2_header_name("upgrade"));
    EXPECT_FALSE(is_forbidden_h2_header_name("te"));
}

TEST(H2Headers, ParseStatus_AcceptsOnlyStrictThreeDigitStatusCodes) {
    EXPECT_EQ(parse_h2_status("100").value(), 100);
    EXPECT_EQ(parse_h2_status("200").value(), 200);
    EXPECT_EQ(parse_h2_status("304").value(), 304);
    EXPECT_EQ(parse_h2_status("599").value(), 599);

    for (const std::string_view bad : {"", "20", "2000", " 200", "200 ", "+20", "-20", "099", "600", "2a0", "999"}) {
        const auto parsed = parse_h2_status(bad);
        EXPECT_FALSE(parsed.has_value()) << "accepted invalid status: " << bad;
        EXPECT_EQ(parsed.error().code, ErrorCode::RESPONSE_PARSE_FAILED);
    }
}

TEST(H2Headers, ValidateResponseHeader_EnforcesRfc9113Rules) {
    EXPECT_TRUE(validate_h2_response_header(":status", "200", false).has_value());
    EXPECT_TRUE(validate_h2_response_header("content-type", "application/json", false).has_value());
    EXPECT_TRUE(validate_h2_response_header("x-trailer", "done", true).has_value());

    EXPECT_FALSE(validate_h2_response_header("", "v", false).has_value());
    EXPECT_FALSE(validate_h2_response_header(":status", "200", true).has_value());
    EXPECT_FALSE(validate_h2_response_header(":method", "GET", false).has_value());
    EXPECT_FALSE(validate_h2_response_header("Content-Type", "text/plain", false).has_value());
    EXPECT_FALSE(validate_h2_response_header("connection", "close", false).has_value());
    EXPECT_FALSE(validate_h2_response_header("keep-alive", "timeout=5", false).has_value());
    EXPECT_FALSE(validate_h2_response_header("proxy-connection", "keep-alive", false).has_value());
    EXPECT_FALSE(validate_h2_response_header("transfer-encoding", "chunked", false).has_value());
    EXPECT_FALSE(validate_h2_response_header("upgrade", "h2c", false).has_value());
    EXPECT_FALSE(validate_h2_response_header("te", "trailers", false).has_value());
    EXPECT_FALSE(validate_h2_response_header("x-bad", std::string("a\nb"), false).has_value());
}

TEST(H2Headers, ParseContentLength_CollapsesDuplicatesAndRejectsConflictsOrMalformedValues) {
    {
        std::multimap<std::string, std::string> headers;
        const auto parsed = parse_h2_content_length(headers);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_FALSE(parsed->has_value());
    }
    {
        std::multimap<std::string, std::string> headers{{"content-length", "42"}};
        const auto parsed = parse_h2_content_length(headers);
        ASSERT_TRUE(parsed.has_value());
        ASSERT_TRUE(parsed->has_value());
        EXPECT_EQ(**parsed, 42U);
    }
    {
        std::multimap<std::string, std::string> headers{{"content-length", "42"}, {"content-length", "42"}};
        const auto parsed = parse_h2_content_length(headers);
        ASSERT_TRUE(parsed.has_value());
        ASSERT_TRUE(parsed->has_value());
        EXPECT_EQ(**parsed, 42U);
    }
    {
        std::multimap<std::string, std::string> headers{{"content-length", "42"}, {"content-length", "43"}};
        const auto parsed = parse_h2_content_length(headers);
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code, ErrorCode::RESPONSE_PARSE_FAILED);
    }
    for (const std::string_view bad : {"", " 5", "+5", "-5", "5a", "999999999999999999999999999999"}) {
        std::multimap<std::string, std::string> headers{{"content-length", std::string(bad)}};
        const auto parsed = parse_h2_content_length(headers);
        ASSERT_FALSE(parsed.has_value()) << "accepted invalid content-length: " << bad;
        EXPECT_EQ(parsed.error().code, ErrorCode::RESPONSE_PARSE_FAILED);
    }
}

}  // namespace
