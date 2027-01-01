//
// Unit tests for local validation paths of the classic UDP/TCP DNS exchange
// (src/infrastructure/dns/transport/exchange.cpp): a malformed local query
// never reaches a socket or enters the UDP->TCP fallback.
//

#include <array>
#include <cstdint>

#include <gtest/gtest.h>

#include "coro/coro.h"
#include "domain/error/dns_error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/transport/exchange.h"

namespace {

/// A 12-octet header with QDCOUNT = 0: enough bytes for the header check, not a
/// question. The exchanges own their sockets, so a case whose verdict is
/// INVALID_QUERY is also the proof that none was opened.
constexpr std::array<std::uint8_t, 12> ZERO_QUESTION_HEADER{};

TEST(ClassicExchange, query_udp_HeaderWithoutQuestion_IsInvalidQueryBeforeAnySocket) {
    const auto server = *domain::InetAddress::parse("203.0.113.10");

    const auto result = coro::run(dns::detail::query_udp(server, 53, ZERO_QUESTION_HEADER));

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, domain::DnsError::INVALID_QUERY);
}

TEST(ClassicExchange, query_classic_HeaderWithoutQuestion_IsInvalidQueryWithoutTcpFallback) {
    // The attempt budget also wraps the UDP->TCP fallback; a query that never
    // becomes wire traffic must be rejected without entering it.
    const auto server = *domain::InetAddress::parse("203.0.113.10");

    const auto result = coro::run(dns::detail::query_classic(server, 53, ZERO_QUESTION_HEADER));

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, domain::DnsError::INVALID_QUERY);
}

}  // namespace
