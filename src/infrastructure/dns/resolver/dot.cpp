#include "dot.h"

#include <array>
#include <coroutine>  // IWYU pragma: keep — coroutine lowering
#include <exception>
#include <expected>
#include <span>
#include <stdexcept>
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
#include "infrastructure/dns/transport/exchange.h"
#include "infrastructure/network/factory/default_stream_factory.h"
#include "infrastructure/network/transport/stream.h"

namespace dns {
namespace {
constexpr std::array<unsigned char, 4> ALPN_DOT = {3, 'd', 'o', 't'};

[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, detail::SessionExchangeError>> exchange_dns(
    net::Stream& stream, const std::span<const std::uint8_t> query, const std::span<const std::uint8_t> framed) {
    auto response = co_await detail::exchange_framed_stream(stream, framed, "DoT");
    if (!response) {
        const auto action = response.error().code == domain::DnsError::CONNECTION
                                ? detail::SessionFailureAction::DROP_AND_REPAIR
                                : detail::SessionFailureAction::DROP;
        co_return std::unexpected(detail::SessionExchangeError{.error = std::move(response.error()), .action = action});
    }
    if (auto valid = validator::validate_complete_response(query, *response, "DoT server"); !valid) {
        co_return std::unexpected(detail::SessionExchangeError{
            .error = std::move(valid.error()),
            .action = detail::SessionFailureAction::DROP,
        });
    }
    co_return std::move(*response);
}
}  // namespace

/// Honors deferred close() on entry/exit and drops the stream if the query
/// unwinds abnormally (e.g. cancellation or an internal defect).
struct DotResolver::SessionGuard {
    DotResolver& self;
    int uncaught_on_entry;

    explicit SessionGuard(DotResolver& resolver) noexcept
        : self(resolver), uncaught_on_entry(std::uncaught_exceptions()) {
        if (self.close_requested_) {
            self.close_requested_ = false;
            self.drop_stream();
        }
    }

    SessionGuard(const SessionGuard&) = delete;
    SessionGuard& operator=(const SessionGuard&) = delete;

    ~SessionGuard() noexcept {
        if (std::uncaught_exceptions() > uncaught_on_entry) {
            self.drop_stream();
        } else if (self.close_requested_) {
            self.close_requested_ = false;
            self.drop_stream();
        }
    }
};

DotResolver::DotResolver(DotEndpoint endpoint, DotOptions options)
    : host_(std::move(endpoint.host)), port_(endpoint.port), options_(std::move(options)) {
    if (host_.empty() || host_.contains('\0') || port_ == 0) {
        throw std::invalid_argument("DoT endpoint requires a host and a nonzero port");
    }
    detail::normalize_transport_options(options_, host_, ALPN_DOT);
}

DotResolver::~DotResolver() {
    drop_stream();
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DotResolver::query(
    std::string host, const domain::RecordKind kind) {
    auto guard = co_await mutex_.lock();
    co_return co_await detail::bounded_query([this, &host, kind]() { return query_once(std::move(host), kind); },
                                             options_.policy);
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DotResolver::query_once(
    std::string host, const domain::RecordKind kind) {
    const SessionGuard session_guard{*this};
    auto query_bytes = build_padded_query(host, to_record_type(kind));
    if (!query_bytes) {
        co_return std::unexpected(std::move(query_bytes.error()));
    }
    const auto framed = frame_message(*query_bytes);
    if (!framed) {
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, "DoT query exceeds the framing limit"});
    }

    auto response =
        co_await detail::exchange_with_single_repair([this]() { return ensure_stream(); },
                                                     [&query_bytes, &framed](const AcquiredStream& acquired) {
                                                         return exchange_dns(*acquired.stream, *query_bytes, *framed);
                                                     },
                                                     [this](const AcquiredStream&) noexcept { drop_stream(); });
    if (!response) {
        co_return std::unexpected(std::move(response.error()));
    }
    SPDLOG_TRACE(R"(Resolver #{} query succeeded ({} bytes) for "{}")", id(), response->size(), host);
    co_return std::move(*response);
}

coro::Task<std::expected<DotResolver::AcquiredStream, domain::DnsErrorInfo>> DotResolver::ensure_stream() {
    if (stream_ && !stream_->connected()) {
        drop_stream();
    }
    if (stream_) {
        co_return AcquiredStream{.stream = stream_.get(), .reused = true};
    }
    net::DefaultStreamFactory fallback;
    net::StreamFactory& factory = options_.factory ? *options_.factory : fallback;
    auto dialed = co_await detail::dial_endpoint(
        options_.resolve, host_, "DoT", options_.policy.connect_budget, [&](const domain::InetAddress& address) {
            return factory.create_tls(address, port_, options_.connect, options_.tls, options_.tls_context);
        });
    if (!dialed) {
        drop_stream();
        co_return std::unexpected(std::move(dialed.error()));
    }
    stream_ = std::move(*dialed);
    co_return AcquiredStream{.stream = stream_.get(), .reused = false};
}

void DotResolver::close() noexcept {
    if (mutex_.locked()) {
        close_requested_ = true;
        return;
    }
    drop_stream();
}

void DotResolver::drop_stream() noexcept {
    if (stream_) {
        stream_->close();
        stream_.reset();
    }
}

}  // namespace dns
