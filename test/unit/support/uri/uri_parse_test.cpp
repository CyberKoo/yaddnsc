// Unit tests for uri.h / uri.cpp — URI parsing (scheme, host, port, path).
//
// Verifies:
//   - Parsing of well-formed URIs (scheme, host, port, path, query, fragment).
//   - Default ports and omission.
//   - IPv6 literal addresses.
//   - Path extraction with and without scheme.
// =============================================================================

#include <expected>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "support/uri/uri.h"

// ===========================================================================
// Basic parsing
// ===========================================================================

TEST(UriParseTest, SimpleHttp) {
    auto uri = support::Uri::parse("http://example.com/path").value();
    EXPECT_EQ(uri.get_schema(), "http");
    EXPECT_EQ(uri.get_host(), "example.com");
    EXPECT_EQ(uri.get_path(), "/path");
    EXPECT_EQ(uri.get_port(), 80);  // default for http
}

TEST(UriParseTest, HttpsWithPort) {
    auto uri = support::Uri::parse("https://example.com:8443/api/v1").value();
    EXPECT_EQ(uri.get_schema(), "https");
    EXPECT_EQ(uri.get_host(), "example.com");
    EXPECT_EQ(uri.get_port(), 8443);
    EXPECT_EQ(uri.get_path(), "/api/v1");
}

TEST(UriParseTest, DefaultHttpsPort) {
    auto uri = support::Uri::parse("https://example.com").value();
    EXPECT_EQ(uri.get_port(), 443);  // default for https
}

TEST(UriParseTest, WithQueryString) {
    auto uri = support::Uri::parse("https://example.com/path?key=value&foo=bar").value();
    EXPECT_EQ(uri.get_path(), "/path");
    EXPECT_EQ(uri.get_query_string(), "key=value&foo=bar");
}

TEST(UriParseTest, WithFragmentIgnored) {
    auto uri = support::Uri::parse("http://example.com/path#section").value();
    EXPECT_EQ(uri.get_path(), "/path");
    EXPECT_TRUE(uri.get_query_string().empty());
}

// ===========================================================================
// Host and authority
// ===========================================================================

TEST(UriParseTest, HostOnly) {
    auto uri = support::Uri::parse("http://example.com").value();
    EXPECT_EQ(uri.get_host(), "example.com");
    EXPECT_EQ(uri.get_path(), "/");
}

TEST(UriParseTest, HostnameIsLowercased) {
    auto uri = support::Uri::parse("HTTP://EXAMPLE.COM/Path").value();
    EXPECT_EQ(uri.get_schema(), "http");
    EXPECT_EQ(uri.get_host(), "example.com");
}

TEST(UriParseTest, IPv6Literal) {
    auto uri = support::Uri::parse("http://[::1]:8080/path").value();
    EXPECT_EQ(uri.get_host(), "::1");
    EXPECT_EQ(uri.get_host_literal(), "[::1]");
    EXPECT_EQ(uri.get_port(), 8080);
}

TEST(UriParseTest, IPv6LiteralDefaultPort) {
    auto uri = support::Uri::parse("https://[::1]/path").value();
    EXPECT_EQ(uri.get_host(), "::1");
    EXPECT_EQ(uri.get_port(), 443);
}

TEST(UriParseTest, BareIPv6NoScheme) {
    auto uri = support::Uri::parse("[::1]:53").value();
    EXPECT_EQ(uri.get_host(), "::1");
    EXPECT_EQ(uri.get_port(), 53);
}

TEST(UriParseTest, HostPortNoScheme) {
    auto uri = support::Uri::parse("example.com:8080").value();
    EXPECT_EQ(uri.get_host(), "example.com");
    EXPECT_EQ(uri.get_port(), 8080);
    EXPECT_TRUE(uri.get_schema().empty());
}

TEST(UriParseTest, HostNoPortNoScheme) {
    auto uri = support::Uri::parse("example.com").value();
    EXPECT_EQ(uri.get_host(), "example.com");
    EXPECT_EQ(uri.get_port(), 0);
}

TEST(UriParseTest, TLSPort) {
    auto uri = support::Uri::parse("tls://1.1.1.1:853").value();
    EXPECT_EQ(uri.get_schema(), "tls");
    EXPECT_EQ(uri.get_host(), "1.1.1.1");
    EXPECT_EQ(uri.get_port(), 853);
}

TEST(UriParseTest, UnknownScheme) {
    auto uri = support::Uri::parse("unknown://host").value();
    EXPECT_EQ(uri.get_schema(), "unknown");
    EXPECT_EQ(uri.get_host(), "host");
    EXPECT_EQ(uri.get_port(), 0);
}

TEST(UriParseTest, SchemeOnlyEmptyAuthority_ReturnsError) {
    const auto uri = support::Uri::parse("http://");
    ASSERT_FALSE(uri.has_value());
    EXPECT_EQ(uri.error(), support::UriError::EMPTY_HOST);
}

TEST(UriParseTest, EmptyAuthorityWithScheme_ReturnsError) {
    const auto uri = support::Uri::parse("http:///path");
    ASSERT_FALSE(uri.has_value());
    EXPECT_EQ(uri.error(), support::UriError::EMPTY_HOST);
}

TEST(UriParseTest, Empty_ReturnsDefault) {
    auto uri = support::Uri::parse("").value();
    EXPECT_TRUE(uri.get_schema().empty());
    EXPECT_TRUE(uri.get_host().empty());
    EXPECT_TRUE(uri.get_path().empty());
}

// ===========================================================================
// Path
// ===========================================================================

TEST(UriParseTest, PathOnly) {
    auto uri = support::Uri::parse("/absolute/path").value();
    EXPECT_TRUE(uri.get_schema().empty());
    EXPECT_TRUE(uri.get_host().empty());
    EXPECT_EQ(uri.get_path(), "/absolute/path");
}

TEST(UriParseTest, RelativePathNoScheme) {
    auto uri = support::Uri::parse("./relative/path").value();
    EXPECT_TRUE(uri.get_schema().empty());
    EXPECT_EQ(uri.get_path(), "./relative/path");
}

TEST(UriParseTest, RootPath) {
    auto uri = support::Uri::parse("http://example.com").value();
    EXPECT_EQ(uri.get_path(), "/");
}

TEST(UriParseTest, EmptyPathWithQuery) {
    auto uri = support::Uri::parse("http://example.com?query=1").value();
    EXPECT_EQ(uri.get_path(), "/");
    EXPECT_EQ(uri.get_query_string(), "query=1");
}

TEST(UriParseTest, QueryBeforePath_DefaultPath) {
    auto uri = support::Uri::parse("http://example.com?query/path").value();
    EXPECT_EQ(uri.get_schema(), "http");
    EXPECT_EQ(uri.get_host(), "example.com");
    EXPECT_EQ(uri.get_query_string(), "query/path");
    EXPECT_EQ(uri.get_path(), "/");
}

TEST(UriParseTest, PathBeforeQuery_NormalBehavior) {
    auto uri = support::Uri::parse("http://example.com/path?query").value();
    EXPECT_EQ(uri.get_schema(), "http");
    EXPECT_EQ(uri.get_host(), "example.com");
    EXPECT_EQ(uri.get_path(), "/path");
    EXPECT_EQ(uri.get_query_string(), "query");
}

TEST(UriParseTest, QueryWithoutPath_DefaultPath) {
    auto uri = support::Uri::parse("http://example.com?query").value();
    EXPECT_EQ(uri.get_schema(), "http");
    EXPECT_EQ(uri.get_host(), "example.com");
    EXPECT_EQ(uri.get_query_string(), "query");
    EXPECT_EQ(uri.get_path(), "/");
}
