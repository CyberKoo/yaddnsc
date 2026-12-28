//
// Unit tests for DoqResolver — RFC 9250 wire framing (ID=0, 128-byte padding,
// 2-byte length prefix), ALPN/SNI wiring, connection reuse, single-reconnect
// repair on connection loss, and malformed-response handling.
//

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "coro/checkpoint.hpp"
#include "coro/clock.h"
#include "coro/loop.h"
#include "coro/notification.hpp"
#include "coro/run.hpp"
#include "coro/sleep.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/codec/framing.hpp"
#include "infrastructure/dns/codec/parser.h"
#include "infrastructure/dns/codec/util.hpp"
#include "infrastructure/dns/resolver/doq.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "infrastructure/network/transport/quic_options.h"
#include "infrastructure/network/transport/quic_stream.h"
#include "support/bytes.hpp"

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

using StreamHandler = std::function<coro::Task<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>>(
    std::vector<std::uint8_t>)>;

using SyncExchangeHandler =
    std::function<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>(std::span<const std::uint8_t>)>;

/// Scripted fake bidirectional QuicStream: buffers writes, invokes @p handler
/// on `finish()`, and streams the resulting bytes (or error) from `read_some()`.
class FakeQuicStream final : public net::QuicStream {
public:
    FakeQuicStream(const std::uint64_t id, StreamHandler handler, std::function<void()> on_conn_failed = {})
        : id_(id), handler_(std::move(handler)), on_conn_failed_(std::move(on_conn_failed)) {}

    coro::Task<std::expected<std::size_t, net::QuicStreamError>> read_some(std::span<std::uint8_t> buffer) override {
        co_await coro::checkpoint();
        if (closed_) {
            co_return std::unexpected(net::QuicStreamError::closed(id_));
        }
        if (reset_) {
            co_return std::unexpected(net::QuicStreamError::stream_reset(reset_code_, id_));
        }
        if (buffer.empty()) {
            co_return std::size_t{0};
        }
        if (!response_ready_) {
            co_return std::unexpected(net::QuicStreamError::invalid_state(id_));
        }
        if (response_error_) {
            co_return std::unexpected(*response_error_);
        }
        if (read_offset_ >= response_.size()) {
            remote_fin_ = true;
            co_return std::unexpected(net::QuicStreamError::end_of_stream(id_));
        }
        const std::size_t remaining = response_.size() - read_offset_;
        const std::size_t to_copy = std::min(remaining, buffer.size());
        std::copy_n(response_.data() + read_offset_, to_copy, buffer.data());
        read_offset_ += to_copy;
        co_return to_copy;
    }

    coro::Task<std::expected<std::size_t, net::QuicStreamError>> send_some(
        const std::span<const std::uint8_t> data) override {
        co_await coro::checkpoint();
        if (closed_ || local_fin_) {
            co_return std::unexpected(net::QuicStreamError::closed(id_));
        }
        if (reset_) {
            co_return std::unexpected(net::QuicStreamError::stream_reset(reset_code_, id_));
        }
        if (data.empty()) {
            co_return std::size_t{0};
        }
        request_.insert(request_.end(), data.begin(), data.end());
        co_return data.size();
    }

    coro::Task<std::expected<void, net::QuicStreamError>> finish() override {
        co_await coro::checkpoint();
        if (closed_) {
            co_return std::unexpected(net::QuicStreamError::closed(id_));
        }
        if (reset_) {
            co_return std::unexpected(net::QuicStreamError::stream_reset(reset_code_, id_));
        }
        if (local_fin_) {
            co_return {};
        }
        local_fin_ = true;
        auto result = co_await handler_(request_);
        response_ready_ = true;
        if (!result) {
            response_error_ = result.error();
            if (result.error().code() == net::QuicStreamErrorCode::CONNECTION_FAILED && on_conn_failed_) {
                on_conn_failed_();
            }
        } else {
            response_ = std::move(*result);
        }
        co_return {};
    }

    coro::Task<std::expected<void, net::QuicStreamError>> reset(const std::uint64_t app_error_code) override {
        co_await coro::checkpoint();
        reset_ = true;
        reset_code_ = app_error_code;
        co_return {};
    }

    void close() noexcept override { closed_ = true; }

    [[nodiscard]] std::uint64_t id() const noexcept override { return id_; }

    [[nodiscard]] net::QuicStreamType type() const noexcept override { return net::QuicStreamType::BIDI; }

    [[nodiscard]] net::QuicStreamState state() const noexcept override {
        if (closed_ || (local_fin_ && remote_fin_)) {
            return net::QuicStreamState::CLOSED;
        }
        if (reset_) {
            return net::QuicStreamState::RESET;
        }
        if (local_fin_) {
            return net::QuicStreamState::HALF_CLOSED_LOCAL;
        }
        if (remote_fin_) {
            return net::QuicStreamState::HALF_CLOSED_REMOTE;
        }
        return net::QuicStreamState::OPEN;
    }

    [[nodiscard]] bool connected() const noexcept override {
        return !closed_ && !reset_ && !(local_fin_ && remote_fin_);
    }

private:
    std::uint64_t id_{0};
    StreamHandler handler_;
    std::function<void()> on_conn_failed_;
    std::vector<std::uint8_t> request_;
    std::vector<std::uint8_t> response_;
    std::optional<net::QuicStreamError> response_error_;
    std::size_t read_offset_{0};
    bool response_ready_{false};
    bool local_fin_{false};
    bool remote_fin_{false};
    bool closed_{false};
    bool reset_{false};
    std::optional<std::uint64_t> reset_code_;
};

class FakeQuicConnection final : public net::QuicConnection {
public:
    explicit FakeQuicConnection(SyncExchangeHandler handler, std::optional<net::IoError> connect_error = std::nullopt,
                                std::function<std::optional<net::QuicStreamError>()> open_error = {},
                                std::string negotiated_alpn = "doq", int* closed_counter = nullptr)
        : handler_(std::move(handler)), connect_error_(connect_error), open_error_(std::move(open_error)),
          negotiated_alpn_(std::move(negotiated_alpn)), closed_counter_(closed_counter) {}

    coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
        if (connect_error_) {
            connected_ = false;
            co_return std::unexpected(*connect_error_);
        }
        connected_ = true;
        co_return {};
    }

    coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> open_stream(
        const net::QuicStreamType type) override {
        co_await coro::checkpoint();
        EXPECT_EQ(type, net::QuicStreamType::BIDI);
        if (!connected_) {
            co_return std::unexpected(net::QuicStreamError::connection_failed());
        }
        if (open_error_) {
            if (auto err = open_error_()) {
                if (err->code() == net::QuicStreamErrorCode::CONNECTION_FAILED) {
                    connected_ = false;
                }
                co_return std::unexpected(*err);
            }
        }
        const std::uint64_t id = next_stream_id_;
        next_stream_id_ += 4U;
        co_return std::make_unique<FakeQuicStream>(
            id,
            [handler = handler_](std::vector<std::uint8_t> req)
                -> coro::Task<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>> {
                co_return handler(req);
            },
            [this]() { connected_ = false; });
    }

    coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> accept_stream() override {
        co_await coro::checkpoint();
        co_return std::unexpected(net::QuicStreamError::incoming_streams_disabled());
    }

    void close() noexcept override {
        if (connected_ && closed_counter_ != nullptr) {
            ++(*closed_counter_);
        }
        connected_ = false;
    }

    [[nodiscard]] bool connected() const noexcept override { return connected_; }

    [[nodiscard]] std::string_view selected_alpn() const noexcept override {
        return connected_ ? negotiated_alpn_ : std::string_view{};
    }

private:
    SyncExchangeHandler handler_;
    std::optional<net::IoError> connect_error_;
    std::function<std::optional<net::QuicStreamError>()> open_error_;
    std::string negotiated_alpn_{"doq"};
    int* closed_counter_{nullptr};
    std::uint64_t next_stream_id_{0};
    bool connected_{false};
};

class FakeQuicFactory final : public net::QuicConnectionFactory {
public:
    explicit FakeQuicFactory(SyncExchangeHandler handler, std::optional<net::IoError> connect_error = std::nullopt,
                             std::function<std::optional<net::QuicStreamError>()> open_error = {},
                             std::string negotiated_alpn = "doq")
        : handler_(std::move(handler)), connect_error_(connect_error), open_error_(std::move(open_error)),
          negotiated_alpn_(std::move(negotiated_alpn)) {}

    std::unique_ptr<net::QuicConnection> create_quic(const domain::InetAddress address, const std::uint16_t port,
                                                     const net::ConnectOptions&, const net::TlsOptions& tls_options,
                                                     std::shared_ptr<const net::QuicContext>,
                                                     const net::QuicOptions& quic_options) override {
        ++created_count;
        last_address = address;
        last_port = port;
        last_sni = tls_options.sni_hostname;
        last_alpn.assign(tls_options.alpn_proto.begin(), tls_options.alpn_proto.end());
        last_quic_options = quic_options;
        return std::make_unique<FakeQuicConnection>(handler_, connect_error_, open_error_, negotiated_alpn_,
                                                    &closed_count);
    }

    int created_count{0};
    int closed_count{0};
    std::optional<domain::InetAddress> last_address;
    std::uint16_t last_port{0};
    std::optional<std::string> last_sni;
    std::vector<unsigned char> last_alpn;
    net::QuicOptions last_quic_options{};

private:
    SyncExchangeHandler handler_;
    std::optional<net::IoError> connect_error_;
    std::function<std::optional<net::QuicStreamError>()> open_error_;
    std::string negotiated_alpn_{"doq"};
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
    auto factory =
        std::make_shared<FakeQuicFactory>([&captured_queries](const std::span<const std::uint8_t> framed)
                                              -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
            EXPECT_GE(framed.size(), 14U);
            const auto declared_len = support::bytes::read_u16_be(framed);
            EXPECT_EQ(framed.size(), static_cast<std::size_t>(declared_len) + 2U);
            const auto query = framed.subspan(2);
            // RFC 9250 §4.2.1: Message ID MUST be 0.
            EXPECT_EQ(support::bytes::read_u16_be(query), 0U);
            // RFC 8467 §4.1: Padded to a 128-octet multiple.
            EXPECT_EQ(query.size() % 128U, 0U);
            captured_queries.emplace_back(query.begin(), query.end());

            const auto response = build_a_response(query, {203, 0, 113, 42});
            const auto framed_resp = dns::frame_message(response);
            EXPECT_TRUE(framed_resp.has_value());
            return *framed_resp;
        });

    dns::DoqOptions options;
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
    EXPECT_EQ(factory->last_quic_options.app_errors.graceful_close, 0x00U);
    EXPECT_EQ(factory->last_quic_options.app_errors.stream_cancel, 0x03U);
    EXPECT_EQ(factory->last_quic_options.incoming_streams, net::QuicIncomingStreamPolicy::REJECT);
    EXPECT_EQ(factory->last_quic_options.incoming_stream_reject_code, 0x02U);

    const auto parsed = dns::parse_strings(*first, "example.com", dns::RecordType::A);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->records.size(), 1U);
    EXPECT_EQ(parsed->records[0], "203.0.113.42");
}

TEST(DoqResolverTest, RepairsLostReusedConnectionOnce) {
    int attempts = 0;
    auto factory =
        std::make_shared<FakeQuicFactory>([&attempts](const std::span<const std::uint8_t> framed)
                                              -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
            ++attempts;
            if (attempts == 2) {
                return std::unexpected(net::QuicStreamError::connection_failed());
            }
            const auto response = build_a_response(framed.subspan(2), {198, 51, 100, 7});
            return *dns::frame_message(response);
        });

    dns::DoqOptions options;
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
            [](const std::span<const std::uint8_t>) -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
                return std::vector<std::uint8_t>{0x00, 0x20, 0x01, 0x02};
            });
        dns::DoqOptions options;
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
        auto factory =
            std::make_shared<FakeQuicFactory>([](const std::span<const std::uint8_t> framed)
                                                  -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
                const auto response = build_a_response(framed.subspan(2), {192, 0, 2, 1}, /*truncated=*/true);
                return *dns::frame_message(response);
            });
        dns::DoqOptions options;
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
        auto factory =
            std::make_shared<FakeQuicFactory>([&calls](const std::span<const std::uint8_t> framed)
                                                  -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
                ++calls;
                if (calls == 2) {
                    return std::vector<std::uint8_t>(dns::MAX_RESPONSE_SIZE + 16U, std::uint8_t{0xAA});
                }
                const auto response = build_a_response(framed.subspan(2), {192, 0, 2, 2});
                return *dns::frame_message(response);
            });
        dns::DoqOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("127.0.0.1", 853, std::move(options));

        coro::Loop loop;
        ASSERT_TRUE(coro::run(loop, resolver.query("ok.example", domain::RecordKind::A)).has_value());
        const auto oversized = coro::run(loop, resolver.query("big.example", domain::RecordKind::A));
        ASSERT_FALSE(oversized.has_value());
        EXPECT_EQ(oversized.error().code, domain::DnsError::PARSE);
        ASSERT_TRUE(coro::run(loop, resolver.query("after.example", domain::RecordKind::A)).has_value());
        EXPECT_EQ(calls, 3);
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

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> open_stream(
            const net::QuicStreamType) override {
            co_await coro::checkpoint();
            const std::uint64_t id = next_id_;
            next_id_ += 4U;
            co_return std::make_unique<FakeQuicStream>(
                id,
                [this](const std::vector<std::uint8_t> framed)
                    -> coro::Task<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>> {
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
                        // Only returns if the second query enters its stream concurrently.
                        co_await state_.both_arrived.wait();
                    }
                    --state_.in_flight;
                    const auto response =
                        build_a_response(query, {203, 0, 113, is_first ? std::uint8_t{1} : std::uint8_t{2}});
                    co_return *dns::frame_message(response);
                });
        }

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> accept_stream() override {
            co_await coro::checkpoint();
            co_return std::unexpected(net::QuicStreamError::incoming_streams_disabled());
        }

        void close() noexcept override { connected_ = false; }

        [[nodiscard]] bool connected() const noexcept override { return connected_; }

        [[nodiscard]] std::string_view selected_alpn() const noexcept override { return connected_ ? "doq" : ""; }

    private:
        BarrierState& state_;
        std::uint64_t next_id_{0};
        bool connected_{false};
    };

    class BarrierQuicFactory final : public net::QuicConnectionFactory {
    public:
        explicit BarrierQuicFactory(BarrierState& state) : state_(state) {}

        std::unique_ptr<net::QuicConnection> create_quic(domain::InetAddress, std::uint16_t, const net::ConnectOptions&,
                                                         const net::TlsOptions&,
                                                         std::shared_ptr<const net::QuicContext>,
                                                         const net::QuicOptions&) override {
            ++state_.created;
            return std::make_unique<BarrierQuicConnection>(state_);
        }

    private:
        BarrierState& state_;
    };

    BarrierState state;
    auto factory = std::make_shared<BarrierQuicFactory>(state);
    dns::DoqOptions options;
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

TEST(DoqResolverTest, IsolatesPeerStreamResetAndMapsRfc9250ErrorCodes) {
    struct Case {
        net::QuicStreamError stream_error;
        domain::DnsError expected_code;
        std::string_view expected_substring;
    };

    const std::vector<Case> cases{
        {net::QuicStreamError::stream_reset(0x00U), domain::DnsError::RETRY, "DOQ_NO_ERROR"},
        {net::QuicStreamError::stream_reset(0x01U), domain::DnsError::RETRY, "DOQ_INTERNAL_ERROR"},
        {net::QuicStreamError::stream_reset(0x02U), domain::DnsError::PARSE, "DOQ_PROTOCOL_ERROR"},
        {net::QuicStreamError::stream_reset(0x03U), domain::DnsError::RETRY, "DOQ_REQUEST_CANCELLED"},
        {net::QuicStreamError::stream_reset(0x04U), domain::DnsError::RETRY, "DOQ_EXCESSIVE_LOAD"},
        {net::QuicStreamError::stream_reset(0x05U), domain::DnsError::RETRY, "DOQ_UNSPECIFIED_ERROR"},
        {net::QuicStreamError::stream_reset(0xd098ea5eU), domain::DnsError::RETRY, "0xd098ea5e"},
        {net::QuicStreamError::stream_reset(), domain::DnsError::RETRY, "reset by peer"},
    };

    std::optional<net::QuicStreamError> injected;
    auto factory =
        std::make_shared<FakeQuicFactory>([&injected](const std::span<const std::uint8_t> framed)
                                              -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
            if (injected) {
                return std::unexpected(*injected);
            }
            const auto response = build_a_response(framed.subspan(2), {203, 0, 113, 55});
            return *dns::frame_message(response);
        });

    dns::DoqOptions options;
    options.resolve = static_resolver("127.0.0.1");
    options.factory = factory;
    dns::DoqResolver resolver("127.0.0.1", 853, std::move(options));

    coro::Loop loop;
    ASSERT_TRUE(coro::run(loop, resolver.query("warmup.example", domain::RecordKind::A)).has_value());
    EXPECT_EQ(factory->created_count, 1);

    for (const auto& test_case : cases) {
        injected = test_case.stream_error;
        const auto res = coro::run(loop, resolver.query("reset.example", domain::RecordKind::A));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, test_case.expected_code);
        EXPECT_NE(res.error().message.find(test_case.expected_substring), std::string::npos) << res.error().message;
        EXPECT_EQ(factory->created_count, 1);
    }

    // The shared connection must remain usable without reconnecting.
    injected.reset();
    ASSERT_TRUE(coro::run(loop, resolver.query("after.example", domain::RecordKind::A)).has_value());
    EXPECT_EQ(factory->created_count, 1);
}

TEST(DoqResolverTest, MapsPeerConnectionCloseAppErrorsAndControlsRepair) {
    // 1. Graceful peer CONNECTION_CLOSE (DOQ_NO_ERROR) on a reused connection repairs once.
    {
        int calls = 0;
        auto factory =
            std::make_shared<FakeQuicFactory>([&calls](const std::span<const std::uint8_t> framed)
                                                  -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
                ++calls;
                if (calls == 2) {
                    return std::unexpected(net::QuicStreamError::connection_failed(0x00U));
                }
                const auto response = build_a_response(framed.subspan(2), {198, 51, 100, 10});
                return *dns::frame_message(response);
            });
        dns::DoqOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("127.0.0.1", 853, std::move(options));

        coro::Loop loop;
        ASSERT_TRUE(coro::run(loop, resolver.query("one.example", domain::RecordKind::A)).has_value());
        ASSERT_TRUE(coro::run(loop, resolver.query("two.example", domain::RecordKind::A)).has_value());
        EXPECT_EQ(calls, 3);
        EXPECT_EQ(factory->created_count, 2);
    }

    // 2. Peer CONNECTION_CLOSE (DOQ_EXCESSIVE_LOAD) drops the dead connection and returns RETRY without immediate
    // repair.
    {
        int calls = 0;
        auto factory =
            std::make_shared<FakeQuicFactory>([&calls](const std::span<const std::uint8_t> framed)
                                                  -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
                ++calls;
                if (calls == 2) {
                    return std::unexpected(net::QuicStreamError::connection_failed(0x04U));
                }
                const auto response = build_a_response(framed.subspan(2), {198, 51, 100, 11});
                return *dns::frame_message(response);
            });
        dns::DoqOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("127.0.0.1", 853, std::move(options));

        coro::Loop loop;
        ASSERT_TRUE(coro::run(loop, resolver.query("one.example", domain::RecordKind::A)).has_value());
        const auto overloaded = coro::run(loop, resolver.query("two.example", domain::RecordKind::A));
        ASSERT_FALSE(overloaded.has_value());
        EXPECT_EQ(overloaded.error().code, domain::DnsError::RETRY);
        EXPECT_NE(overloaded.error().message.find("DOQ_EXCESSIVE_LOAD"), std::string::npos);
        EXPECT_EQ(factory->created_count, 1);

        // Next caller establishes a fresh connection.
        ASSERT_TRUE(coro::run(loop, resolver.query("three.example", domain::RecordKind::A)).has_value());
        EXPECT_EQ(factory->created_count, 2);
    }

    // 3. Peer CONNECTION_CLOSE (DOQ_PROTOCOL_ERROR) drops the dead connection and returns PARSE without repair.
    {
        int calls = 0;
        auto factory =
            std::make_shared<FakeQuicFactory>([&calls](const std::span<const std::uint8_t> framed)
                                                  -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
                ++calls;
                if (calls == 2) {
                    return std::unexpected(net::QuicStreamError::connection_failed(0x02U));
                }
                const auto response = build_a_response(framed.subspan(2), {198, 51, 100, 12});
                return *dns::frame_message(response);
            });
        dns::DoqOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("127.0.0.1", 853, std::move(options));

        coro::Loop loop;
        ASSERT_TRUE(coro::run(loop, resolver.query("one.example", domain::RecordKind::A)).has_value());
        const auto proto_err = coro::run(loop, resolver.query("two.example", domain::RecordKind::A));
        ASSERT_FALSE(proto_err.has_value());
        EXPECT_EQ(proto_err.error().code, domain::DnsError::PARSE);
        EXPECT_NE(proto_err.error().message.find("DOQ_PROTOCOL_ERROR"), std::string::npos);
        EXPECT_EQ(factory->created_count, 1);
    }
}

TEST(DoqResolverTest, DistinguishesTlsHandshakeFailureFromGenericConnectionFailure) {
    auto empty_handler =
        [](const std::span<const std::uint8_t>) -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
        return std::unexpected(net::QuicStreamError::connection_failed());
    };

    {
        auto factory = std::make_shared<FakeQuicFactory>(empty_handler, net::IoError::TLS_HANDSHAKE_FAILED);
        dns::DoqOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("doq.example", 853, std::move(options));

        coro::Loop loop;
        const auto res = coro::run(loop, resolver.query("a.example", domain::RecordKind::A));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, domain::DnsError::CONNECTION);
        EXPECT_NE(res.error().message.find("TLS handshake"), std::string::npos);
    }

    {
        auto factory = std::make_shared<FakeQuicFactory>(empty_handler, net::IoError::CONNECTION_FAILED);
        dns::DoqOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("doq.example", 853, std::move(options));

        coro::Loop loop;
        const auto res = coro::run(loop, resolver.query("a.example", domain::RecordKind::A));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, domain::DnsError::CONNECTION);
        EXPECT_EQ(res.error().message.find("TLS handshake"), std::string::npos);
    }
}

TEST(DoqResolverTest, IsolatesConcurrentStreamResetWithoutInterruptingSiblingQuery) {
    struct SharedState {
        std::size_t calls{0};
        coro::Notification both_entered;
        int created{0};
        bool closed{false};
    };

    class IsolationQuicConnection final : public net::QuicConnection {
    public:
        explicit IsolationQuicConnection(SharedState& state) : state_(state) {}

        coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
            connected_ = true;
            co_return {};
        }

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> open_stream(
            const net::QuicStreamType) override {
            co_await coro::checkpoint();
            const std::uint64_t id = next_id_;
            next_id_ += 4U;
            co_return std::make_unique<FakeQuicStream>(
                id,
                [this](const std::vector<std::uint8_t> framed)
                    -> coro::Task<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>> {
                    const std::vector<std::uint8_t> query(framed.begin() + 2, framed.end());
                    const std::size_t call_index = ++state_.calls;
                    if (call_index == 1) {
                        co_await state_.both_entered.wait();
                        if (!connected_) {
                            co_return std::unexpected(net::QuicStreamError::connection_failed());
                        }
                        const auto response = build_a_response(query, {203, 0, 113, 77});
                        co_return *dns::frame_message(response);
                    }
                    if (call_index == 2) {
                        state_.both_entered.notify();
                        co_return std::unexpected(net::QuicStreamError::stream_reset(0x01U));
                    }
                    const auto response = build_a_response(query, {203, 0, 113, 78});
                    co_return *dns::frame_message(response);
                });
        }

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> accept_stream() override {
            co_await coro::checkpoint();
            co_return std::unexpected(net::QuicStreamError::incoming_streams_disabled());
        }

        void close() noexcept override {
            connected_ = false;
            state_.closed = true;
        }

        [[nodiscard]] bool connected() const noexcept override { return connected_; }

        [[nodiscard]] std::string_view selected_alpn() const noexcept override { return connected_ ? "doq" : ""; }

    private:
        SharedState& state_;
        std::uint64_t next_id_{0};
        bool connected_{false};
    };

    class IsolationQuicFactory final : public net::QuicConnectionFactory {
    public:
        explicit IsolationQuicFactory(SharedState& state) : state_(state) {}

        std::unique_ptr<net::QuicConnection> create_quic(domain::InetAddress, std::uint16_t, const net::ConnectOptions&,
                                                         const net::TlsOptions&,
                                                         std::shared_ptr<const net::QuicContext>,
                                                         const net::QuicOptions&) override {
            ++state_.created;
            return std::make_unique<IsolationQuicConnection>(state_);
        }

    private:
        SharedState& state_;
    };

    SharedState state;
    auto factory = std::make_shared<IsolationQuicFactory>(state);
    dns::DoqOptions options;
    options.resolve = static_resolver("127.0.0.1");
    options.factory = factory;
    dns::DoqResolver resolver("doq.example", 853, std::move(options));

    auto run_query = [](dns::DoqResolver& r, std::string h,
                        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) -> coro::Task<void> {
        out = co_await r.query(std::move(h), domain::RecordKind::A);
    };

    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> sibling;
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> failed;
    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_query(resolver, "sibling.example", sibling));
            group.spawn(run_query(resolver, "reset.example", failed));
            co_return;
        });
    }());

    ASSERT_TRUE(sibling.has_value());
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code, domain::DnsError::RETRY);
    EXPECT_FALSE(state.closed);
    EXPECT_EQ(state.created, 1);

    const auto followup = coro::run(loop, resolver.query("after.example", domain::RecordKind::A));
    ASSERT_TRUE(followup.has_value());
    EXPECT_EQ(state.created, 1);
}

TEST(DoqResolverTest, WaitingForInitialHandshakeRunsUnderAdmissionOutsideAttemptBudget) {
    struct HandshakeState {
        int created{0};
    };

    class SlowHandshakeConnection final : public net::QuicConnection {
    public:
        coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
            co_await coro::sleep_for(std::chrono::milliseconds{800});
            connected_ = true;
            co_return {};
        }

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> open_stream(
            const net::QuicStreamType) override {
            co_await coro::checkpoint();
            const std::uint64_t id = next_id_;
            next_id_ += 4U;
            co_return std::make_unique<FakeQuicStream>(
                id,
                [](const std::vector<std::uint8_t> framed)
                    -> coro::Task<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>> {
                    co_await coro::sleep_for(std::chrono::milliseconds{400});
                    const auto response =
                        build_a_response(std::span<const std::uint8_t>(framed).subspan(2), {203, 0, 113, 99});
                    co_return *dns::frame_message(response);
                });
        }

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> accept_stream() override {
            co_await coro::checkpoint();
            co_return std::unexpected(net::QuicStreamError::incoming_streams_disabled());
        }

        void close() noexcept override { connected_ = false; }

        [[nodiscard]] bool connected() const noexcept override { return connected_; }

        [[nodiscard]] std::string_view selected_alpn() const noexcept override { return connected_ ? "doq" : ""; }

    private:
        std::uint64_t next_id_{0};
        bool connected_{false};
    };

    class SlowHandshakeFactory final : public net::QuicConnectionFactory {
    public:
        explicit SlowHandshakeFactory(HandshakeState& state) : state_(state) {}

        std::unique_ptr<net::QuicConnection> create_quic(domain::InetAddress, std::uint16_t, const net::ConnectOptions&,
                                                         const net::TlsOptions&,
                                                         std::shared_ptr<const net::QuicContext>,
                                                         const net::QuicOptions&) override {
            ++state_.created;
            return std::make_unique<SlowHandshakeConnection>();
        }

    private:
        HandshakeState& state_;
    };

    HandshakeState state;
    auto factory = std::make_shared<SlowHandshakeFactory>(state);
    dns::DoqOptions options;
    options.policy.attempt_budget = std::chrono::milliseconds{1000};
    options.policy.connect_budget = std::chrono::milliseconds{1000};
    options.resolve = static_resolver("127.0.0.1");
    options.factory = factory;
    dns::DoqResolver resolver("doq.example", 853, std::move(options));

    // Query 1 dials (800ms) + exchanges (400ms) = 1200ms -> times out its own 1000ms attempt budget.
    // Query 2 waits 800ms on admission (outside its 1000ms attempt budget), then runs its 400ms exchange
    // on the warm connection and succeeds!
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> first;
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> second;
    auto run_delayed = [](dns::DoqResolver& r, std::string h, std::chrono::milliseconds delay,
                          std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) -> coro::Task<void> {
        if (delay.count() > 0) {
            co_await coro::sleep_for(delay);
        }
        out = co_await r.query(std::move(h), domain::RecordKind::A);
    };
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_delayed(resolver, "one.example", std::chrono::milliseconds{0}, first));
            group.spawn(run_delayed(resolver, "two.example", std::chrono::milliseconds{10}, second));
            co_return;
        });
    }());

    EXPECT_EQ(state.created, 1);
    ASSERT_FALSE(first.has_value());
    EXPECT_EQ(first.error().code, domain::DnsError::RETRY);
    ASSERT_TRUE(second.has_value());
}

TEST(DoqResolverTest, DeferredCloseCoversQueuedAdmissionWaiters) {
    struct CloseState {
        int created{0};
        int closed{0};
        int exchanges{0};
    };

    class TrackedHandshakeConnection final : public net::QuicConnection {
    public:
        explicit TrackedHandshakeConnection(CloseState& state) : state_(state) {}

        coro::Task<std::expected<void, net::IoError>> ensure_connected() override {
            co_await coro::sleep_for(std::chrono::milliseconds{50});
            connected_ = true;
            co_return {};
        }

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> open_stream(
            const net::QuicStreamType) override {
            co_await coro::checkpoint();
            const std::uint64_t id = next_id_;
            next_id_ += 4U;
            co_return std::make_unique<FakeQuicStream>(
                id,
                [this](const std::vector<std::uint8_t> framed)
                    -> coro::Task<std::expected<std::vector<std::uint8_t>, net::QuicStreamError>> {
                    const int seq = ++state_.exchanges;
                    // Query 1 finishes quickly while Query 2 takes slightly longer on the shared connection.
                    co_await coro::sleep_for(std::chrono::milliseconds{seq == 1 ? 10 : 40});
                    const auto response =
                        build_a_response(std::span<const std::uint8_t>(framed).subspan(2), {203, 0, 113, 77});
                    co_return *dns::frame_message(response);
                });
        }

        coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> accept_stream() override {
            co_await coro::checkpoint();
            co_return std::unexpected(net::QuicStreamError::incoming_streams_disabled());
        }

        void close() noexcept override {
            if (connected_) {
                connected_ = false;
                ++state_.closed;
            }
        }

        [[nodiscard]] bool connected() const noexcept override { return connected_; }

        [[nodiscard]] std::string_view selected_alpn() const noexcept override { return connected_ ? "doq" : ""; }

    private:
        CloseState& state_;
        std::uint64_t next_id_{0};
        bool connected_{false};
    };

    class TrackedFactory final : public net::QuicConnectionFactory {
    public:
        explicit TrackedFactory(CloseState& state) : state_(state) {}

        std::unique_ptr<net::QuicConnection> create_quic(domain::InetAddress, std::uint16_t, const net::ConnectOptions&,
                                                         const net::TlsOptions&,
                                                         std::shared_ptr<const net::QuicContext>,
                                                         const net::QuicOptions&) override {
            ++state_.created;
            return std::make_unique<TrackedHandshakeConnection>(state_);
        }

    private:
        CloseState& state_;
    };

    CloseState state;
    dns::DoqOptions options;
    options.policy.attempt_budget = std::chrono::milliseconds{1000};
    options.policy.connect_budget = std::chrono::milliseconds{1000};
    options.resolve = static_resolver("127.0.0.1");
    options.factory = std::make_shared<TrackedFactory>(state);
    dns::DoqResolver resolver("doq.example", 853, std::move(options));

    // Sequence under test:
    //  1. Q1 starts dialing at t=0ms.
    //  2. Q2 enters query() at t=10ms and queues on connect_mutex_.
    //  3. close() is called at t=20ms while Q1 is still dialing and Q2 is queued in admission.
    //  4. Q1 completes at t=60ms — close MUST stay deferred until Q2 also finishes (t=90ms),
    //     so Q2 reuses Q1's connection without dialing a second connection after close().
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> first;
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> second;
    int closed_before_second_finished = -1;

    auto run_query = [](dns::DoqResolver& r, std::string h, std::chrono::milliseconds delay,
                        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out, int* closed_probe,
                        const CloseState* close_state) -> coro::Task<void> {
        if (delay.count() > 0) {
            co_await coro::sleep_for(delay);
        }
        out = co_await r.query(std::move(h), domain::RecordKind::A);
        if (closed_probe != nullptr && close_state != nullptr) {
            *closed_probe = close_state->closed;
        }
    };
    auto trigger_close = [](dns::DoqResolver& r) -> coro::Task<void> {
        co_await coro::sleep_for(std::chrono::milliseconds{20});
        r.close();
    };

    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_query(resolver, "one.example", std::chrono::milliseconds{0}, first,
                                  &closed_before_second_finished, &state));
            group.spawn(run_query(resolver, "two.example", std::chrono::milliseconds{10}, second, nullptr, nullptr));
            group.spawn(trigger_close(resolver));
            co_return;
        });
    }());

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(state.created, 1);
    EXPECT_EQ(closed_before_second_finished, 0);
    EXPECT_EQ(state.closed, 1);
}

TEST(DoqResolverTest, RejectsConnectionWhenNegotiatedAlpnIsNotDoq) {
    for (const std::string_view bad_alpn : {"", "h3"}) {
        SCOPED_TRACE(bad_alpn);
        bool handler_called = false;
        auto factory = std::make_shared<FakeQuicFactory>(
            [&handler_called](
                const std::span<const std::uint8_t>) -> std::expected<std::vector<std::uint8_t>, net::QuicStreamError> {
                handler_called = true;
                return std::unexpected(net::QuicStreamError::connection_failed());
            },
            std::nullopt, std::function<std::optional<net::QuicStreamError>()>{}, std::string{bad_alpn});

        dns::DoqOptions options;
        options.resolve = static_resolver("127.0.0.1");
        options.factory = factory;
        dns::DoqResolver resolver("doq.example", 853, std::move(options));

        coro::Loop loop;
        const auto res = coro::run(loop, resolver.query("a.example", domain::RecordKind::A));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, domain::DnsError::CONNECTION);
        EXPECT_NE(res.error().message.find("ALPN"), std::string::npos) << res.error().message;
        EXPECT_FALSE(handler_called);
        EXPECT_EQ(factory->created_count, 1);
        EXPECT_EQ(factory->closed_count, 1);

        // Connection must not be cached: a second query dials again instead of reusing it.
        const auto res2 = coro::run(loop, resolver.query("b.example", domain::RecordKind::A));
        ASSERT_FALSE(res2.has_value());
        EXPECT_EQ(factory->created_count, 2);
        EXPECT_EQ(factory->closed_count, 2);
    }
}

}  // namespace
