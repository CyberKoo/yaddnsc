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
#include "infrastructure/dns/codec/dns_packet_exception.h"
#include "infrastructure/dns/codec/framing.h"
#include "infrastructure/dns/codec/query_util.h"
#include "infrastructure/dns/codec/util.hpp"
#include "infrastructure/dns/codec/validator.h"
#include "infrastructure/dns/resolver/query_budget.hpp"
#include "infrastructure/network/factory/default_quic_factory.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "support/fmt.hpp"

namespace dns {
namespace {

constexpr unsigned char ALPN_DOQ[] = {3, 'd', 'o', 'q'};
constexpr std::size_t MAX_FRAMED_DOQ_RESPONSE = MAX_RESPONSE_SIZE + 2;

// RFC 9250 §4.3 DoQ application error codes.
constexpr std::uint64_t DOQ_NO_ERROR = 0x00;
constexpr std::uint64_t DOQ_INTERNAL_ERROR = 0x01;
constexpr std::uint64_t DOQ_PROTOCOL_ERROR = 0x02;
constexpr std::uint64_t DOQ_REQUEST_CANCELLED = 0x03;
constexpr std::uint64_t DOQ_EXCESSIVE_LOAD = 0x04;
constexpr std::uint64_t DOQ_UNSPECIFIED_ERROR = 0x05;

constexpr net::QuicAppErrorCodes DOQ_APP_ERRORS{
    .graceful_close = DOQ_NO_ERROR,
    .stream_cancel = DOQ_REQUEST_CANCELLED,
};

enum class ConnectionAction { KEEP, DROP, DROP_AND_REPAIR };

struct ExchangeFailure {
    domain::DnsErrorInfo error;
    ConnectionAction action{ConnectionAction::KEEP};
};

[[nodiscard]] std::string format_doq_app_error(const std::uint64_t code) {
    switch (code) {
        case DOQ_NO_ERROR:
            return "DOQ_NO_ERROR";
        case DOQ_INTERNAL_ERROR:
            return "DOQ_INTERNAL_ERROR";
        case DOQ_PROTOCOL_ERROR:
            return "DOQ_PROTOCOL_ERROR";
        case DOQ_REQUEST_CANCELLED:
            return "DOQ_REQUEST_CANCELLED";
        case DOQ_EXCESSIVE_LOAD:
            return "DOQ_EXCESSIVE_LOAD";
        case DOQ_UNSPECIFIED_ERROR:
            return "DOQ_UNSPECIFIED_ERROR";
        default:
            return fmt::format("error code 0x{:x}", code);
    }
}

/// Single-source RFC 9250 §4.3 mapping shared by stream resets and connection closes.
[[nodiscard]] std::pair<domain::DnsError, ConnectionAction> classify_doq_app_error(
    const std::uint64_t app_code, const bool is_connection_close) noexcept {
    if (app_code == DOQ_PROTOCOL_ERROR) {
        return {domain::DnsError::PARSE, is_connection_close ? ConnectionAction::DROP : ConnectionAction::KEEP};
    }
    if (app_code == DOQ_EXCESSIVE_LOAD) {
        return {domain::DnsError::RETRY, is_connection_close ? ConnectionAction::DROP : ConnectionAction::KEEP};
    }
    if (is_connection_close) {
        return {domain::DnsError::CONNECTION, ConnectionAction::DROP_AND_REPAIR};
    }
    return {domain::DnsError::RETRY, ConnectionAction::KEEP};
}

[[nodiscard]] ExchangeFailure map_quic_stream_error(const net::QuicStreamError& error) {
    switch (error.code()) {
        case net::QuicStreamErrorCode::RESPONSE_TOO_LARGE:
            return {.error = {domain::DnsError::PARSE, "DoQ server response exceeded framing limit"},
                    .action = ConnectionAction::KEEP};
        case net::QuicStreamErrorCode::STREAM_LIMIT:
            return {.error = {domain::DnsError::RETRY, "DoQ connection reached peer stream concurrency limit"},
                    .action = ConnectionAction::KEEP};
        case net::QuicStreamErrorCode::STREAM_RESET: {
            if (!error.app_error_code()) {
                return {.error = {domain::DnsError::RETRY, "DoQ stream reset by peer"},
                        .action = ConnectionAction::KEEP};
            }
            const std::uint64_t app_code = *error.app_error_code();
            const auto [dns_code, action] = classify_doq_app_error(app_code, /*is_connection_close=*/false);
            return {.error = {dns_code, fmt::format("DoQ server reset stream with {}", format_doq_app_error(app_code))},
                    .action = action};
        }
        case net::QuicStreamErrorCode::CONNECTION_FAILED: {
            if (!error.app_error_code()) {
                return {.error = {domain::DnsError::CONNECTION, "DoQ stream exchange failed"},
                        .action = ConnectionAction::DROP_AND_REPAIR};
            }
            const std::uint64_t app_code = *error.app_error_code();
            const auto [dns_code, action] = classify_doq_app_error(app_code, /*is_connection_close=*/true);
            return {.error = {dns_code,
                              fmt::format("DoQ server closed connection with {}", format_doq_app_error(app_code))},
                    .action = action};
        }
    }
    return {.error = {domain::DnsError::CONNECTION, "DoQ stream exchange failed"},
            .action = ConnectionAction::DROP_AND_REPAIR};
}

[[nodiscard]] coro::Task<std::expected<void, domain::DnsErrorInfo>> connect_with_budget(net::QuicConnection& connection,
                                                                                        const Policy& policy) {
    auto connected =
        co_await coro::with_timeout(policy.connect_budget, [&connection]() { return connection.ensure_connected(); });
    if (connected.timed_out) {
        co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::RETRY, "DoQ connection timed out"});
    }
    if (!*connected) {
        if (connected->error() == net::IoError::TLS_HANDSHAKE_FAILED) {
            co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONNECTION, "DoQ TLS handshake failed"});
        }
        co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONNECTION, "DoQ connection failed"});
    }
    co_return {};
}

/// One framed DoQ exchange on a fresh bidirectional stream; no retry or recovery here.
[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, ExchangeFailure>> exchange_dns(
    net::QuicConnection& connection, const std::span<const std::uint8_t> query,
    const std::span<const std::uint8_t> framed) {
    auto raw = co_await connection.exchange_stream(framed, MAX_FRAMED_DOQ_RESPONSE);
    if (!raw) {
        co_return std::unexpected(map_quic_stream_error(raw.error()));
    }
    if (raw->size() < 2) {
        co_return std::unexpected(
            ExchangeFailure{.error = {domain::DnsError::PARSE, "DoQ server returned a truncated length prefix"}});
    }
    const auto length = read_length(std::span<const std::uint8_t, 2>{raw->data(), 2});
    if (!length || raw->size() != static_cast<std::size_t>(*length) + 2) {
        co_return std::unexpected(ExchangeFailure{
            .error = {domain::DnsError::PARSE, "DoQ server announced an invalid or mismatched response length"}});
    }
    std::vector<std::uint8_t> response(raw->begin() + 2, raw->end());
    if (auto valid = Validator::validate_response(query, response); !valid) {
        co_return std::unexpected(ExchangeFailure{.error = std::move(valid.error())});
    }
    if (detail::is_truncated(response)) {
        co_return std::unexpected(
            ExchangeFailure{.error = {domain::DnsError::PARSE, "DoQ server returned a truncated (TC) answer"}});
    }
    co_return response;
}

}  // namespace

DoqResolver::DoqResolver(std::string host, const std::uint16_t port, DoqEndpointOptions options)
    : host_(std::move(host)), port_(port), options_(std::move(options)) {
    if (host_.empty() || host_.find('\0') != std::string::npos || port_ == 0 || port_ == 53) {
        throw std::invalid_argument("DoQ endpoint requires a host and a nonzero port other than 53");
    }
    options_.tls.alpn_proto = ALPN_DOQ;
    if (!options_.tls.sni_hostname && !domain::InetAddress::parse(host_)) {
        options_.tls.sni_hostname = host_;
    }
}

DoqResolver::~DoqResolver() noexcept {
    drop_connection();
}

struct DoqResolver::InFlightGuard {
    DoqResolver& self;

    explicit InFlightGuard(DoqResolver& resolver) noexcept : self(resolver) { ++self.in_flight_; }

    InFlightGuard(const InFlightGuard&) = delete;
    InFlightGuard& operator=(const InFlightGuard&) = delete;

    ~InFlightGuard() noexcept {
        --self.in_flight_;
        if (self.in_flight_ == 0 && self.close_requested_) {
            self.close_requested_ = false;
            self.drop_connection();
        }
    }
};

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DoqResolver::query(
    std::string host, const domain::RecordKind kind) {
    co_return co_await detail::bounded_query([this, &host, kind]() { return query_once(host, kind); }, options_.policy);
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DoqResolver::query_once(
    std::string host, const domain::RecordKind kind) {
    const InFlightGuard guard{*this};
    try {
        // RFC 9250 §4.2.1: Message ID MUST be set to 0.
        const auto query_bytes = build_padded_query(host, Util::type_to_record_type(kind), std::uint16_t{0});
        const auto framed = frame_message(query_bytes);
        if (!framed) {
            co_return std::unexpected(
                domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, "DoQ query exceeds the framing limit"});
        }
        const bool reused = connection_ != nullptr && connection_->connected();
        auto ready = co_await ensure_connection();
        if (!ready) {
            co_return std::unexpected(std::move(ready.error()));
        }
        const auto conn = std::move(ready->first);
        const auto epoch = ready->second;
        auto response = co_await exchange_dns(*conn, query_bytes, *framed);
        if (!response) {
            const ConnectionAction action = response.error().action;
            const bool repair = reused && action == ConnectionAction::DROP_AND_REPAIR;
            if (action != ConnectionAction::KEEP && connection_epoch_ == epoch) {
                drop_connection();
            }
            if (!repair) {
                co_return std::unexpected(std::move(response.error().error));
            }
            auto retry_ready = co_await ensure_connection();
            if (!retry_ready) {
                co_return std::unexpected(std::move(retry_ready.error()));
            }
            const auto retry_conn = std::move(retry_ready->first);
            const auto retry_epoch = retry_ready->second;
            response = co_await exchange_dns(*retry_conn, query_bytes, *framed);
            if (!response) {
                if (response.error().action != ConnectionAction::KEEP && connection_epoch_ == retry_epoch) {
                    drop_connection();
                }
                co_return std::unexpected(std::move(response.error().error));
            }
        }
        SPDLOG_TRACE(R"(Resolver #{} query succeeded ({} bytes) for "{}")", id(), response->size(), host);
        co_return std::move(*response);
    } catch (const coro::Cancelled&) {
        // Only this query's stream was reset inside exchange_stream(); leave the
        // shared connection intact for concurrent sibling queries.
        throw;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const DnsPacketException& error) {
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY,
                                 fmt::format(R"(Failed to build a DNS query for "{}": {})", host, error.what())});
    } catch (...) {
        throw;
    }
}

coro::Task<std::expected<std::pair<std::shared_ptr<net::QuicConnection>, std::uint64_t>, domain::DnsErrorInfo>>
DoqResolver::ensure_connection() {
    if (connection_ && connection_->connected()) {
        co_return std::pair{connection_, connection_epoch_};
    }
    auto guard = co_await connect_mutex_.lock();
    if (connection_ && !connection_->connected()) {
        drop_connection();
    }
    if (connection_) {
        co_return std::pair{connection_, connection_epoch_};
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
        auto connection = std::shared_ptr<net::QuicConnection>(
            factory.create_quic(address, port_, options_.connect, options_.tls, options_.quic_context, DOQ_APP_ERRORS));
        auto connected = co_await connect_with_budget(*connection, options_.policy);
        if (connected) {
            ++connection_epoch_;
            connection_ = std::move(connection);
            co_return std::pair{connection_, connection_epoch_};
        }
        last = std::move(connected.error());
    }
    co_return std::unexpected(std::move(last));
}

void DoqResolver::close() noexcept {
    if (in_flight_ > 0) {
        close_requested_ = true;
        return;
    }
    drop_connection();
}

void DoqResolver::drop_connection() noexcept {
    if (connection_) {
        ++connection_epoch_;
        connection_->close();
        connection_.reset();
    }
}

}  // namespace dns
