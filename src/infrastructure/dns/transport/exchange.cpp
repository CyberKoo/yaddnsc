#include "exchange.h"

#include <array>
#include <chrono>
#include <coroutine>  // IWYU pragma: keep — coroutine lowering
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>
#include <yaddnsc/util/format.hpp>

#include "coro/scope.hpp"
#include "coro/sleep.hpp"
#include "domain/error/dns_error.h"
#include "infrastructure/dns/codec/framing.hpp"
#include "infrastructure/dns/codec/types.h"
#include "infrastructure/dns/codec/validator.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/transport/datagram.h"
#include "infrastructure/network/transport/stream.h"
#include "infrastructure/network/transport/tcp_stream.h"
#include "infrastructure/network/transport/udp_socket.h"
#include "support/fmt.hpp"

namespace dns::detail {
namespace {

[[nodiscard]] domain::DnsErrorInfo connection_error(const std::string_view stage, const domain::InetAddress& server,
                                                    const std::uint16_t port) {
    return {domain::DnsError::CONNECTION, fmt::format("DNS {} to {}:{} failed", stage, server.to_string(), port)};
}

[[nodiscard]] domain::DnsErrorInfo budget_exceeded(const std::string_view stage, const domain::InetAddress& server,
                                                   const std::uint16_t port, const Policy& policy) {
    return {domain::DnsError::RETRY, fmt::format("DNS {} to {}:{} timed out after {}ms", stage, server.to_string(),
                                                 port, policy.wire_budget.count())};
}

[[nodiscard]] coro::Task<std::expected<UdpAnswer, domain::DnsErrorInfo>> exchange_udp(
    const domain::InetAddress server, const std::uint16_t port, const std::span<const std::uint8_t> query,
    const Question& asked) {
    net::UdpSocket socket{server.get_family()};
    if (auto sent = co_await socket.send_to(server, port, query); !sent) {
        co_return std::unexpected(connection_error("UDP send", server, port));
    }
    std::size_t discarded = 0;
    std::array<std::uint8_t, dns::MAX_MESSAGE_SIZE> buffer{};
    for (;;) {
        if (discarded != 0 && discarded % 32 == 0) {
            co_await coro::sleep_for(std::chrono::milliseconds(1));
        }
        ++discarded;
        auto received = co_await socket.recv_from(buffer);
        if (!received) {
            co_return std::unexpected(connection_error("UDP receive", server, port));
        }
        if (received->from != server || received->port != port) {
            continue;
        }
        const auto bytes = std::span(buffer).first(received->size);
        auto matched = validator::match_response(query, asked, bytes);
        if (!matched) {
            co_return std::unexpected(std::move(matched.error()));
        }
        if (!*matched) {
            continue;
        }
        co_return UdpAnswer{.bytes = {bytes.begin(), bytes.end()}, .truncated = received->truncated};
    }
}

enum class FramedExchangeError { SEND_FAILED, RECEIVE_FAILED, INVALID_LENGTH };

[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, FramedExchangeError>> exchange_framed_raw(
    net::Stream& stream, const std::span<const std::uint8_t> framed_query) {
    if (auto sent = co_await stream.send_all(framed_query); !sent) {
        co_return std::unexpected(FramedExchangeError::SEND_FAILED);
    }
    std::array<std::uint8_t, 2> prefix{};
    if (auto received = co_await stream.read_exact(prefix); !received) {
        co_return std::unexpected(FramedExchangeError::RECEIVE_FAILED);
    }
    const auto length = dns::read_length(prefix);
    if (!length) {
        co_return std::unexpected(FramedExchangeError::INVALID_LENGTH);
    }
    std::vector<std::uint8_t> response(*length);
    if (auto received = co_await stream.read_exact(response); !received) {
        co_return std::unexpected(FramedExchangeError::RECEIVE_FAILED);
    }
    co_return response;
}

[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> exchange_tcp(
    const domain::InetAddress server, const std::uint16_t port, const std::span<const std::uint8_t> query) {
    const auto framed = dns::frame_message(query);
    if (!framed) {
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, "DNS query exceeds the classic TCP limit"});
    }
    net::TcpStream stream{server, port};
    if (auto connected = co_await stream.ensure_connected(); !connected) {
        co_return std::unexpected(connection_error("TCP connect", server, port));
    }
    auto response = co_await exchange_framed_raw(stream, *framed);
    if (!response) {
        switch (response.error()) {
            case FramedExchangeError::SEND_FAILED:
                co_return std::unexpected(connection_error("TCP send", server, port));
            case FramedExchangeError::RECEIVE_FAILED:
                co_return std::unexpected(connection_error("TCP receive", server, port));
            case FramedExchangeError::INVALID_LENGTH:
                co_return std::unexpected(domain::DnsErrorInfo{
                    domain::DnsError::PARSE, "DNS TCP server announced an invalid or oversized response length"});
        }
    }
    co_return std::move(*response);
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query_tcp(
    const domain::InetAddress server, const std::uint16_t port, const std::span<const std::uint8_t> query,
    const Policy policy) {
    auto outcome = co_await coro::with_timeout(policy.wire_budget,
                                               [server, port, query]() { return exchange_tcp(server, port, query); });
    if (outcome.timed_out) {
        co_return std::unexpected(budget_exceeded("TCP query", server, port, policy));
    }
    co_return std::move(*outcome);
}

}  // namespace

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> exchange_framed_stream(
    net::Stream& stream, const std::span<const std::uint8_t> framed_query, const std::string_view transport) {
    auto response = co_await exchange_framed_raw(stream, framed_query);
    if (!response) {
        switch (response.error()) {
            case FramedExchangeError::SEND_FAILED:
                co_return std::unexpected(
                    domain::DnsErrorInfo{domain::DnsError::CONNECTION, fmt::format("{} send failed", transport)});
            case FramedExchangeError::RECEIVE_FAILED:
                co_return std::unexpected(
                    domain::DnsErrorInfo{domain::DnsError::CONNECTION, fmt::format("{} receive failed", transport)});
            case FramedExchangeError::INVALID_LENGTH:
                co_return std::unexpected(domain::DnsErrorInfo{
                    domain::DnsError::PARSE,
                    fmt::format("{} server announced an invalid or oversized response length", transport)});
        }
    }
    co_return std::move(*response);
}

coro::Task<std::expected<UdpAnswer, domain::DnsErrorInfo>> query_udp(const domain::InetAddress server,
                                                                     const std::uint16_t port,
                                                                     const std::span<const std::uint8_t> query,
                                                                     const Policy policy) {
    auto asked = validator::parse_request(query);
    if (!asked) {
        co_return std::unexpected(std::move(asked.error()));
    }
    auto outcome = co_await coro::with_timeout(
        policy.wire_budget, [server, port, query, &asked]() { return exchange_udp(server, port, query, *asked); });
    if (outcome.timed_out) {
        co_return std::unexpected(budget_exceeded("UDP query", server, port, policy));
    }
    co_return std::move(*outcome);
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> query_classic(
    const domain::InetAddress server, const std::uint16_t port, const std::span<const std::uint8_t> query,
    const Policy policy) {
    bool tcp_started = false;
    auto outcome = co_await coro::with_timeout(
        policy.attempt_budget,
        [server, port, query, policy,
         &tcp_started]() -> coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> {
            auto udp = co_await query_udp(server, port, query, policy);
            if (!udp) {
                co_return std::unexpected(std::move(udp.error()));
            }
            if (!udp->truncated && !is_truncated(udp->bytes)) {
                co_return std::move(udp->bytes);
            }
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG("DNS UDP response from {}:{} truncated; retrying over TCP", server.to_string(), port);
            }
            tcp_started = true;
            auto tcp = co_await query_tcp(server, port, query, policy);
            if (!tcp) {
                co_return std::unexpected(std::move(tcp.error()));
            }
            if (auto valid = validator::validate_complete_response(query, *tcp, "DNS TCP server"); !valid) {
                co_return std::unexpected(std::move(valid.error()));
            }
            co_return std::move(*tcp);
        });
    if (outcome.timed_out) {
        co_return std::unexpected(domain::DnsErrorInfo{
            domain::DnsError::RETRY,
            fmt::format("DNS {} to {}:{} exhausted the {}ms attempt budget", tcp_started ? "TCP fallback" : "UDP query",
                        server.to_string(), port, policy.attempt_budget.count())});
    }
    co_return std::move(*outcome);
}

}  // namespace dns::detail
