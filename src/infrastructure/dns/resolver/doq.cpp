#include "doq.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "domain/error/dns_error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/codec/framing.hpp"
#include "infrastructure/dns/codec/query_util.hpp"
#include "infrastructure/dns/codec/util.hpp"
#include "infrastructure/dns/codec/validator.h"
#include "infrastructure/dns/resolver/persistent_exchange.hpp"
#include "infrastructure/dns/resolver/query_budget.hpp"
#include "infrastructure/dns/transport/dial.hpp"
#include "infrastructure/network/factory/default_quic_factory.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "infrastructure/network/transport/quic_options.h"
#include "infrastructure/network/transport/quic_stream.h"
#include "support/fmt.hpp"

namespace dns {
namespace {

constexpr std::array<unsigned char, 4> ALPN_DOQ = {3, 'd', 'o', 'q'};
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

constexpr net::QuicOptions DOQ_QUIC_OPTIONS{
    .app_errors = DOQ_APP_ERRORS,
    .incoming_streams = net::QuicIncomingStreamPolicy::REJECT,
    .incoming_stream_reject_code = DOQ_PROTOCOL_ERROR,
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

[[nodiscard]] std::pair<domain::DnsError, detail::SessionFailureAction> classify_doq_app_error(
    const std::uint64_t app_code, const bool is_connection_close) noexcept {
    using Action = detail::SessionFailureAction;
    if (app_code == DOQ_PROTOCOL_ERROR) {
        return {domain::DnsError::PARSE, is_connection_close ? Action::DROP : Action::KEEP};
    }
    if (app_code == DOQ_EXCESSIVE_LOAD) {
        return {domain::DnsError::RETRY, is_connection_close ? Action::DROP : Action::KEEP};
    }
    if (is_connection_close) {
        return {domain::DnsError::CONNECTION, Action::DROP_AND_REPAIR};
    }
    return {domain::DnsError::RETRY, Action::KEEP};
}

[[nodiscard]] detail::SessionExchangeError map_quic_stream_error(const net::QuicStreamError& error) {
    using Action = detail::SessionFailureAction;
    switch (error.code()) {
        case net::QuicStreamErrorCode::RESPONSE_TOO_LARGE:
            return {.error = {domain::DnsError::PARSE, "DoQ server response exceeded framing limit"},
                    .action = Action::KEEP};
        case net::QuicStreamErrorCode::STREAM_RESET: {
            if (!error.app_error_code()) {
                return {.error = {domain::DnsError::RETRY, "DoQ stream reset by peer"}, .action = Action::KEEP};
            }
            const std::uint64_t app_code = *error.app_error_code();
            const auto [dns_code, action] = classify_doq_app_error(app_code, /*is_connection_close=*/false);
            return {.error = {dns_code, fmt::format("DoQ server reset stream with {}", format_doq_app_error(app_code))},
                    .action = action};
        }
        case net::QuicStreamErrorCode::CONNECTION_FAILED: {
            if (!error.app_error_code()) {
                return {.error = {domain::DnsError::CONNECTION, "DoQ stream exchange failed"},
                        .action = Action::DROP_AND_REPAIR};
            }
            const std::uint64_t app_code = *error.app_error_code();
            const auto [dns_code, action] = classify_doq_app_error(app_code, /*is_connection_close=*/true);
            return {.error = {dns_code,
                              fmt::format("DoQ server closed connection with {}", format_doq_app_error(app_code))},
                    .action = action};
        }
        case net::QuicStreamErrorCode::END_OF_STREAM:
        case net::QuicStreamErrorCode::CLOSED:
        case net::QuicStreamErrorCode::INVALID_STATE:
        case net::QuicStreamErrorCode::INCOMING_STREAMS_DISABLED:
            return {.error = {domain::DnsError::CONNECTION, "DoQ stream exchange failed"},
                    .action = Action::DROP_AND_REPAIR};
    }
    return {.error = {domain::DnsError::CONNECTION, "DoQ stream exchange failed"}, .action = Action::DROP_AND_REPAIR};
}

[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, detail::SessionExchangeError>> exchange_dns(
    net::QuicConnection& connection, const std::span<const std::uint8_t> query,
    const std::span<const std::uint8_t> framed) {
    auto raw = co_await connection.exchange_stream(framed, MAX_FRAMED_DOQ_RESPONSE);
    if (!raw) {
        co_return std::unexpected(map_quic_stream_error(raw.error()));
    }
    const auto payload = unframe_message(*raw);
    if (!payload) {
        if (payload.error() == FrameError::TRUNCATED) {
            co_return std::unexpected(detail::SessionExchangeError{
                .error = {domain::DnsError::PARSE, "DoQ server returned a truncated length prefix"}});
        }
        co_return std::unexpected(detail::SessionExchangeError{
            .error = {domain::DnsError::PARSE, "DoQ server announced an invalid or mismatched response length"}});
    }
    if (auto valid = validator::validate_complete_response(query, *payload, "DoQ server"); !valid) {
        co_return std::unexpected(detail::SessionExchangeError{.error = std::move(valid.error())});
    }
    co_return std::vector<std::uint8_t>(payload->begin(), payload->end());
}

}  // namespace

DoqResolver::DoqResolver(DoqEndpoint endpoint, DoqOptions options)
    : host_(std::move(endpoint.host)), port_(endpoint.port), options_(std::move(options)) {
    if (host_.empty() || host_.contains('\0') || port_ == 0 || port_ == 53) {
        throw std::invalid_argument("DoQ endpoint requires a host and a nonzero port other than 53");
    }
    detail::normalize_transport_options(options_, host_, ALPN_DOQ);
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
    // Register in-flight before the first co_await so close() defers teardown
    // across both admission waiters and active attempts (RFC 9250 lifecycle).
    const InFlightGuard guard{*this};

    // Admission: if no live QUIC connection exists, wait for any in-flight
    // handshake under the caller's scope before starting this query's attempt
    // budget (matching DoT/DoH admission semantics). Once connected, concurrent
    // queries multiplex directly without locking; on this single-threaded loop
    // no sibling can preempt between the check below and ensure_connection()'s
    // initial check, so only a post-I/O single-repair reconnect can contend
    // inside attempt_budget.
    std::optional<coro::AsyncMutex::Guard> connect_guard;
    if (!connection_ || !connection_->connected()) {
        auto admission = co_await connect_mutex_.lock();
        if (!connection_ || !connection_->connected()) {
            connect_guard.emplace(std::move(admission));
        }
    }
    co_return co_await detail::bounded_query(
        [this, &host, kind, &connect_guard]() { return query_once(std::move(host), kind, connect_guard); },
        options_.policy);
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DoqResolver::query_once(
    std::string host, const domain::RecordKind kind, std::optional<coro::AsyncMutex::Guard>& connect_guard) {
    // RFC 9250 §4.2.1: Message ID MUST be set to 0.
    auto query_bytes = build_padded_query(host, to_record_type(kind), std::uint16_t{0});
    if (!query_bytes) {
        connect_guard.reset();
        co_return std::unexpected(std::move(query_bytes.error()));
    }
    const auto framed = frame_message(*query_bytes);
    if (!framed) {
        connect_guard.reset();
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, "DoQ query exceeds the framing limit"});
    }

    auto response = co_await detail::exchange_with_single_repair(
        [this, &connect_guard]() { return ensure_connection(connect_guard); },
        [&query_bytes, &framed](const AcquiredConnection& acquired) {
            return exchange_dns(*acquired.connection, *query_bytes, *framed);
        },
        [this](const AcquiredConnection& acquired) noexcept {
            if (connection_epoch_ == acquired.epoch) {
                drop_connection();
            }
        });
    if (!response) {
        co_return std::unexpected(std::move(response.error()));
    }
    SPDLOG_TRACE(R"(Resolver #{} query succeeded ({} bytes) for "{}")", id(), response->size(), host);
    co_return std::move(*response);
}

coro::Task<std::expected<DoqResolver::AcquiredConnection, domain::DnsErrorInfo>> DoqResolver::ensure_connection(
    std::optional<coro::AsyncMutex::Guard>& initial_guard) {
    if (connection_ && connection_->connected()) {
        initial_guard.reset();
        co_return AcquiredConnection{.connection = connection_, .epoch = connection_epoch_, .reused = true};
    }
    // Hold connect_mutex_ only for the duration of dialing; releasing it as soon
    // as the connection is installed lets waiting siblings multiplex immediately.
    auto guard = initial_guard.has_value() ? std::move(*initial_guard) : co_await connect_mutex_.lock();
    initial_guard.reset();
    if (connection_ && !connection_->connected()) {
        drop_connection();
    }
    if (connection_) {
        co_return AcquiredConnection{.connection = connection_, .epoch = connection_epoch_, .reused = true};
    }
    net::DefaultQuicConnectionFactory fallback;
    net::QuicConnectionFactory& factory = options_.factory ? *options_.factory : fallback;
    auto dialed = co_await detail::dial_endpoint(
        options_.resolve, host_, "DoQ", options_.policy.connect_budget, [&](const domain::InetAddress& address) {
            return std::shared_ptr<net::QuicConnection>(factory.create_quic(
                address, port_, options_.connect, options_.tls, options_.quic_context, DOQ_QUIC_OPTIONS));
        });
    if (!dialed) {
        co_return std::unexpected(std::move(dialed.error()));
    }
    if ((*dialed)->selected_alpn() != "doq") {
        (*dialed)->close();
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::CONNECTION, "DoQ server did not negotiate ALPN 'doq'"});
    }
    ++connection_epoch_;
    connection_ = std::move(*dialed);
    co_return AcquiredConnection{.connection = connection_, .epoch = connection_epoch_, .reused = false};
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
