#include "doq.h"

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "coro/cancelled.h"
#include "coro/scope.hpp"
#include "domain/error/dns_error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/bootstrap/bootstrap.h"
#include "infrastructure/dns/dns_packet_exception.h"
#include "infrastructure/dns/query_budget.hpp"
#include "infrastructure/dns/util.hpp"
#include "infrastructure/dns/validator.h"
#include "infrastructure/dns/wire/framing.h"
#include "infrastructure/dns/wire/query_util.h"
#include "infrastructure/network/factory/default_quic_factory.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "support/fmt.hpp"

namespace dns {
namespace {

constexpr unsigned char ALPN_DOQ[] = {3, 'd', 'o', 'q'};
constexpr std::size_t MAX_FRAMED_DOQ_RESPONSE = MAX_RESPONSE_SIZE + 2;

[[nodiscard]] coro::Task<std::expected<void, domain::DnsErrorInfo>> connect_with_budget(net::QuicConnection& connection,
                                                                                        const Policy& policy) {
    auto connected =
        co_await coro::with_timeout(policy.connect_budget, [&connection]() { return connection.ensure_connected(); });
    if (connected.timed_out) {
        co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::RETRY, "DoQ connection timed out"});
    }
    if (!*connected) {
        co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONNECTION, "DoQ connection failed"});
    }
    co_return {};
}

/// One framed DoQ exchange on a fresh bidirectional stream; no retry or recovery here.
[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> exchange_dns(
    net::QuicConnection& connection, const std::span<const std::uint8_t> query,
    const std::span<const std::uint8_t> framed) {
    auto raw = co_await connection.exchange_stream(framed, MAX_FRAMED_DOQ_RESPONSE);
    if (!raw) {
        if (raw.error() == net::IoError::RESPONSE_TOO_LARGE) {
            co_return std::unexpected(
                domain::DnsErrorInfo{domain::DnsError::PARSE, "DoQ server response exceeded framing limit"});
        }
        co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONNECTION, "DoQ stream exchange failed"});
    }
    if (raw->size() < 2) {
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::PARSE, "DoQ server returned a truncated length prefix"});
    }
    const auto length = read_length(std::span<const std::uint8_t, 2>{raw->data(), 2});
    if (!length || raw->size() != static_cast<std::size_t>(*length) + 2) {
        co_return std::unexpected(domain::DnsErrorInfo{
            domain::DnsError::PARSE, "DoQ server announced an invalid or mismatched response length"});
    }
    std::vector<std::uint8_t> response(raw->begin() + 2, raw->end());
    if (auto valid = Validator::validate_response(query, response); !valid) {
        co_return std::unexpected(std::move(valid.error()));
    }
    if (detail::is_truncated(response)) {
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::PARSE, "DoQ server returned a truncated (TC) answer"});
    }
    co_return response;
}

}  // namespace

DoqResolver::DoqResolver(std::string host, const std::uint16_t port, DoqEndpointOptions options)
    : host_(std::move(host)), port_(port), options_(std::move(options)) {
    if (host_.empty() || host_.find('\0') != std::string::npos || port_ == 0) {
        throw std::invalid_argument("DoQ endpoint requires a host and a nonzero port");
    }
    options_.tls.alpn_proto = ALPN_DOQ;
    if (!options_.tls.sni_hostname && !domain::InetAddress::parse(host_)) {
        options_.tls.sni_hostname = host_;
    }
}

DoqResolver::~DoqResolver() noexcept {
    drop_connection();
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DoqResolver::query(
    std::string host, const domain::RecordKind kind) {
    auto guard = co_await mutex_.lock();
    co_return co_await detail::bounded_query([this, &host, kind]() { return query_once(host, kind); }, options_.policy);
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DoqResolver::query_once(
    std::string host, const domain::RecordKind kind) {
    try {
        if (close_requested_) {
            close_requested_ = false;
            drop_connection();
        }
        // RFC 9250 §4.2.1: Message ID MUST be set to 0.
        const auto query_bytes = build_padded_query(host, Util::type_to_record_type(kind), std::uint16_t{0});
        const auto framed = frame_message(query_bytes);
        if (!framed) {
            co_return std::unexpected(
                domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, "DoQ query exceeds the framing limit"});
        }
        const bool reused = connection_ != nullptr && connection_->connected();
        if (auto ready = co_await ensure_connection(); !ready) {
            drop_connection();
            co_return std::unexpected(std::move(ready.error()));
        }
        auto response = co_await exchange_dns(*connection_, query_bytes, *framed);
        if (!response) {
            const bool repair = reused && response.error().code == domain::DnsError::CONNECTION;
            drop_connection();
            if (!repair) {
                co_return std::unexpected(std::move(response.error()));
            }
            if (auto ready = co_await ensure_connection(); !ready) {
                co_return std::unexpected(std::move(ready.error()));
            }
            response = co_await exchange_dns(*connection_, query_bytes, *framed);
            if (!response) {
                drop_connection();
                co_return std::unexpected(std::move(response.error()));
            }
        }
        if (close_requested_) {
            close_requested_ = false;
            drop_connection();
        }
        SPDLOG_TRACE(R"(Resolver #{} query succeeded ({} bytes) for "{}")", id(), response->size(), host);
        co_return std::move(*response);
    } catch (const coro::Cancelled&) {
        drop_connection();
        throw;
    } catch (const std::bad_alloc&) {
        drop_connection();
        throw;
    } catch (const DnsPacketException& error) {
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY,
                                 fmt::format(R"(Failed to build a DNS query for "{}": {})", host, error.what())});
    } catch (...) {
        drop_connection();
        throw;
    }
}

coro::Task<std::expected<void, domain::DnsErrorInfo>> DoqResolver::ensure_connection() {
    if (connection_ && !connection_->connected()) {
        drop_connection();
    }
    if (connection_) {
        co_return {};
    }
    auto resolved = options_.resolve
                        ? co_await options_.resolve(host_, std::nullopt)
                        : co_await bootstrap_resolve(host_, std::nullopt, options_.bootstrap_dns, options_.policy);
    if (!resolved) {
        co_return std::unexpected(domain::DnsErrorInfo{
            domain::DnsError::CONNECTION,
            fmt::format(R"(DoQ endpoint "{}" resolution failed: {})", host_, resolved.error().message)});
    }
    net::DefaultQuicConnectionFactory fallback;
    net::QuicConnectionFactory& factory = options_.factory ? *options_.factory : fallback;
    domain::DnsErrorInfo last{domain::DnsError::CONNECTION, "No DoQ address"};
    for (const auto& address : *resolved) {
        auto connection = factory.create_quic(address, port_, options_.connect, options_.tls, options_.quic_context);
        auto connected = co_await connect_with_budget(*connection, options_.policy);
        if (connected) {
            connection_ = std::move(connection);
            co_return {};
        }
        last = std::move(connected.error());
    }
    co_return std::unexpected(std::move(last));
}

void DoqResolver::close() noexcept {
    if (mutex_.locked()) {
        close_requested_ = true;
        return;
    }
    drop_connection();
}

void DoqResolver::drop_connection() noexcept {
    if (connection_) {
        connection_->close();
        connection_.reset();
    }
}

}  // namespace dns
