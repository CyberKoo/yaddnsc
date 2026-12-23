//
// Unit tests for DoqResolver — RFC 9250 wire framing (ID=0, 128-byte padding,
// 2-byte length prefix), ALPN/SNI wiring, connection reuse, single-reconnect
// repair on connection loss, and malformed-response handling.
//

#include <array>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "coro/loop.h"
#include "coro/notification.hpp"
#include "coro/run.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/codec/framing.h"
#include "infrastructure/dns/codec/parser.h"
#include "infrastructure/dns/resolver/doq.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "support/util/bytes.hpp"

namespace {

/// Build a minimal valid DNS A response matching a DoQ query (copying ID and question).
[[nodiscard]] std::vector<std::uint8_t> build_a_response(const std::span<const std::uint8_t> query,
                                                         const std::array<std::uint8_t, 4> ip,
                                                         const bool truncated = false) {
    // Find end of QNAME starting at byte 12.
    std::size_t pos = 12;
    while (pos < query.size() && query[pos] != 0) {
        pos += 1U + query[pos];
    }
    const std::size_t question_end = pos + 1 + 4;  // root NUL + QTYPE(2) + QCLASS(2)

    std::vector<std::uint8_t> resp;
    resp.reserve(question_end + 16);
    // Header: copy ID, set QR=1, RD=1, RA=1, optional TC=1, QDCOUNT=1, ANCOUNT=1.
    resp.push_back(query[0]);
    resp.push_back(query[1]);
    resp.push_back(static_cast<std::uint8_t>(0x81 | (truncated ? 0x02 : 0x00)));
    resp.push_back(0x80);
    resp.push_back(0x00);
    resp.push_back(0x01);  // QDCOUNT = 1
    resp.push_back(0x00);
    resp.push_back(0x01);  // ANCOUNT = 1
    resp.push_back(0x00);
    resp.push_back(0x00);  // NSCOUNT = 0
    resp.push_back(0x00);
    resp.push_back(0x00);  // ARCOUNT = 0
    // Question section
    resp.insert(resp.end(), query.begin() + 12, query.begin() + static_cast<std::ptrdiff_t>(question_end));
    // Answer: pointer to offset 12 (0xC00C), TYPE=A, CLASS=IN, TTL=60, RDLENGTH=4, RDATA=ip
    resp.push_back(0xC0);
    resp.push_back(0x0C);
    resp.push_back(0x00);
    resp.push_back(0x01);
    resp.push_back(0x00);
    resp.push_back(0x01);
    resp.push_back(0x00);
    resp.push_back(0x00);
    resp.push_back(0x00);
    resp.push_back(0x3C);
    resp.push_back(0x00);
    resp.push_back(0x04);
    resp.insert(resp.end(), ip.begin(), ip.end());
    return resp;
}

using ExchangeHandler =
    std::function<std::expected<std::vector<std::uint8_t>, net::IoError>(std::span<const std::uint8_t>, std::size_t)>;

class FakeQuicConnection final : public net::QuicConnection {
public:
    explicit FakeQuicConnection(ExchangeHandler handler) : handler_(std::move(handler)) {}

    coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
        connected_ = true;
        co_return {};
    }

    coro::Task<std::expected<std::vector<std::uint8_t>, net::IoError>> exchange_stream(
        const std::span<const std::uint8_t> request, const std::size_t max_response_bytes) override {
        if (!connected_) {
            co_return std::unexpected(net::IoError::CONNECTION_FAILED);
        }
        auto result = handler_(request, max_response_bytes);
        if (!result) {
            connected_ = false;
        }
        co_return result;
    }

    void close() noexcept override { connected_ = false; }

    [[nodiscard]] bool connected() const noexcept override { return connected_; }

private:
    ExchangeHandler handler_;
    bool connected_{false};
};

class FakeQuicFactory final : public net::QuicConnectionFactory {
public:
    explicit FakeQuicFactory(ExchangeHandler handler) : handler_(std::move(handler)) {}

    std::unique_ptr<net::QuicConnection> create_quic(const domain::InetAddress address, const std::uint16_t port,
                                                     const net::ConnectOptions&, const net::TlsOptions& tls_options,
                                                     std::shared_ptr<const net::QuicContext>) override {
        ++created_count;
        last_address = address;
        last_port = port;
        last_sni = tls_options.sni_hostname;
        last_alpn.assign(tls_options.alpn_proto.begin(), tls_options.alpn_proto.end());
        return std::make_unique<FakeQuicConnection>(handler_);
    }

    int created_count{0};
    std::optional<domain::InetAddress> last_address;
    std::uint16_t last_port{0};
    std::optional<std::string> last_sni;
    std::vector<unsigned char> last_alpn;

private:
    ExchangeHandler handler_;
};

[[nodiscard]] net::HostResolver static_resolver(const std::string_view ip) {
    const auto addr = *domain::InetAddress::parse(ip);
    return [addr](std::string, std::optional<domain::AddressFamily>)
               -> coro::Task<std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo>> {
        co_return std::vector<domain::InetAddress>{addr};
    };
}

TEST(DoqResolverTest, RejectsInvalidEndpointArguments) {
    EXPECT_THROW({ dns::DoqResolver("", 853, {}); }, std::invalid_argument);
    EXPECT_THROW({ dns::DoqResolver("dns.test", 0, {}); }, std::invalid_argument);
    // RFC 9250 §4.1.1: DoQ MUST NOT use UDP port 53.
    EXPECT_THROW({ dns::DoqResolver("dns.test", 53, {}); }, std::invalid_argument);
    EXPECT_THROW({ dns::DoqResolver(std::string("dns\0test", 8), 853, {}); }, std::invalid_argument);
}

TEST(DoqResolverTest, SendsRfc9250ZeroIdPaddedFramedQueryAndReusesConnection) {
    std::vector<std::vector<std::uint8_t>> captured_queries;
    auto factory = std::make_shared<FakeQuicFactory>(
        [&captured_queries](const std::span<const std::uint8_t> framed,
                            const std::size_t) -> std::expected<std::vector<std::uint8_t>, net::IoError> {
            EXPECT_GE(framed.size(), 14U);
            const auto declared_len = Utils::Bytes::read_u16_be(framed);
            EXPECT_EQ(framed.size(), static_cast<std::size_t>(declared_len) + 2U);
            const auto query = framed.subspan(2);
            // RFC 9250 §4.2.1: Message ID MUST be 0.
            EXPECT_EQ(Utils::Bytes::read_u16_be(query), 0U);
            // RFC 8467 §4.1: Padded to a 128-octet multiple.
            EXPECT_EQ(query.size() % 128U, 0U);
            captured_queries.emplace_back(query.begin(), query.end());

            const auto response = build_a_response(query, {203, 0, 113, 42});
            const auto framed_resp = dns::frame_message(response);
            EXPECT_TRUE(framed_resp.has_value());
            return *framed_resp;
        });

    dns::DoqEndpointOptions options;
    options.resolve = static_resolver("127.0.0.1");
    options.factory = factory;
    dns::DoqResolver resolver("doq.example", 853, std::move(options));

    coro::Loop loop;
    auto first = coro::run(loop, resolver.query("example.com", domain::RecordKind::A));
    auto second = coro::run(loop, resolver.query("example.org", domain::RecordKind::A));

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(captured_queries.size(), 2U);
    EXPECT_EQ(factory->created_count, 1);
    EXPECT_EQ(factory->last_sni, "doq.example");
    const std::vector<unsigned char> expected_alpn{3, 'd', 'o', 'q'};
    EXPECT_EQ(factory->last_alpn, expected_alpn);

    const auto parsed = dns::RecordParser::parse_strings(*first, "example.com", dns::RecordType::A);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "203.0.113.42");
}

TEST(DoqResolverTest, RepairsLostReusedConnectionOnce) {
    int attempts = 0;
    auto factory = std::make_shared<FakeQuicFactory>(
        [&attempts](const std::span<const std::uint8_t> framed,
                    const std::size_t) -> std::expected<std::vector<std::uint8_t>, net::IoError> {
            ++attempts;
            if (attempts == 2) {
                return std::unexpected(net::IoError::CONNECTION_FAILED);
            }
            const auto response = build_a_response(framed.subspan(2), {198, 51, 100, 7});
            return *dns::frame_message(response);
        });

    dns::DoqEndpointOptions options;
    options.resolve = static_resolver("127.0.0.1");
    options.factory = factory;
    dns::DoqResolver resolver("127.0.0.1", 853, std::move(options));

    coro::Loop loop;
    ASSERT_TRUE(coro::run(loop, resolver.query("one.example", domain::RecordKind::A)).has_value());
    const auto repaired = coro::run(loop, resolver.query("two.example", domain::RecordKind::A));
    ASSERT_TRUE(repaired.has_value());
    // IP literal endpoint must not set SNI.
    EXPECT_FALSE(factory->last_sni.has_value());
    EXPECT_EQ(attempts, 3);
    EXPECT_EQ(factory->created_count, 2);
}

TEST(DoqResolverTest, RejectsMalformedAndTruncatedResponsesAsParseErrors) {
    // 1. Mismatched length prefix
    {
        auto factory = std::make_shared<FakeQuicFactory>(
            [](const std::span<const std::uint8_t>,
               const std::size_t) -> std::expected<std::vector<std::uint8_t>, net::IoError> {
                return std::vector<std::uint8_t>{0x00, 0x20, 0x01, 0x02};
            });
        dns::DoqEndpointOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("127.0.0.1", 853, std::move(options));

        coro::Loop loop;
        const auto res = coro::run(loop, resolver.query("example.com", domain::RecordKind::A));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, domain::DnsError::PARSE);
    }

    // 2. TC (truncated) bit set
    {
        auto factory = std::make_shared<FakeQuicFactory>(
            [](const std::span<const std::uint8_t> framed,
               const std::size_t) -> std::expected<std::vector<std::uint8_t>, net::IoError> {
                const auto response = build_a_response(framed.subspan(2), {192, 0, 2, 1}, /*truncated=*/true);
                return *dns::frame_message(response);
            });
        dns::DoqEndpointOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("127.0.0.1", 853, std::move(options));

        coro::Loop loop;
        const auto res = coro::run(loop, resolver.query("example.com", domain::RecordKind::A));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, domain::DnsError::PARSE);
    }

    // 3. Oversized response on a reused connection becomes PARSE without reconnecting
    {
        int calls = 0;
        auto factory = std::make_shared<FakeQuicFactory>(
            [&calls](const std::span<const std::uint8_t> framed,
                     const std::size_t) -> std::expected<std::vector<std::uint8_t>, net::IoError> {
                ++calls;
                if (calls == 2) {
                    return std::unexpected(net::IoError::RESPONSE_TOO_LARGE);
                }
                const auto response = build_a_response(framed.subspan(2), {192, 0, 2, 2});
                return *dns::frame_message(response);
            });
        dns::DoqEndpointOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("127.0.0.1", 853, std::move(options));

        coro::Loop loop;
        ASSERT_TRUE(coro::run(loop, resolver.query("ok.example", domain::RecordKind::A)).has_value());
        const auto oversized = coro::run(loop, resolver.query("big.example", domain::RecordKind::A));
        ASSERT_FALSE(oversized.has_value());
        EXPECT_EQ(oversized.error().code, domain::DnsError::PARSE);
        EXPECT_EQ(calls, 2);
        EXPECT_EQ(factory->created_count, 1);
    }
}

TEST(DoqResolverTest, MultiplexesConcurrentQueriesOverSingleConnection) {
    struct BarrierState {
        std::size_t in_flight{0};
        std::size_t max_in_flight{0};
        coro::Notification both_arrived;
        int created{0};
    };

    class BarrierQuicConnection final : public net::QuicConnection {
    public:
        explicit BarrierQuicConnection(BarrierState& state) : state_(state) {}

        coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
            connected_ = true;
            co_return {};
        }

        coro::Task<std::expected<std::vector<std::uint8_t>, net::IoError>> exchange_stream(
            const std::span<const std::uint8_t> framed, const std::size_t) override {
            const std::vector<std::uint8_t> query(framed.begin() + 2, framed.end());
            ++state_.in_flight;
            if (state_.in_flight > state_.max_in_flight) {
                state_.max_in_flight = state_.in_flight;
            }
            const bool is_first = state_.in_flight == 1;
            if (state_.in_flight == 2) {
                state_.both_arrived.notify();
            }
            if (is_first) {
                // Only returns if the second query enters exchange_stream concurrently.
                co_await state_.both_arrived.wait();
            }
            --state_.in_flight;
            const auto response = build_a_response(query, {203, 0, 113, is_first ? std::uint8_t{1} : std::uint8_t{2}});
            co_return *dns::frame_message(response);
        }

        void close() noexcept override { connected_ = false; }

        [[nodiscard]] bool connected() const noexcept override { return connected_; }

    private:
        BarrierState& state_;
        bool connected_{false};
    };

    class BarrierQuicFactory final : public net::QuicConnectionFactory {
    public:
        explicit BarrierQuicFactory(BarrierState& state) : state_(state) {}

        std::unique_ptr<net::QuicConnection> create_quic(domain::InetAddress, std::uint16_t, const net::ConnectOptions&,
                                                         const net::TlsOptions&,
                                                         std::shared_ptr<const net::QuicContext>) override {
            ++state_.created;
            return std::make_unique<BarrierQuicConnection>(state_);
        }

    private:
        BarrierState& state_;
    };

    BarrierState state;
    auto factory = std::make_shared<BarrierQuicFactory>(state);
    dns::DoqEndpointOptions options;
    options.resolve = static_resolver("127.0.0.1");
    options.factory = factory;
    dns::DoqResolver resolver("doq.example", 853, std::move(options));

    auto run_query = [](dns::DoqResolver& r, std::string h,
                        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) -> coro::Task<void> {
        out = co_await r.query(std::move(h), domain::RecordKind::A);
    };
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> first;
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> second;
    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_query(resolver, "one.example", first));
            group.spawn(run_query(resolver, "two.example", second));
            co_return;
        });
    }());

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(state.created, 1);
    EXPECT_EQ(state.max_in_flight, 2U);
}

}  // namespace
