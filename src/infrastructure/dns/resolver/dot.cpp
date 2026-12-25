#include "dot.h"

#include <array>
#include <coroutine>  // IWYU pragma: keep — coroutine lowering
#include <expected>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>
#include <yaddnsc/util/format.hpp>

#include "coro/cancelled.h"
#include "domain/error/dns_error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/bootstrap/bootstrap.h"
#include "infrastructure/dns/bootstrap/exchange.h"
#include "infrastructure/dns/codec/framing.hpp"
#include "infrastructure/dns/codec/query_util.hpp"
#include "infrastructure/dns/codec/util.hpp"
#include "infrastructure/dns/codec/validator.h"
#include "infrastructure/dns/resolver/query_budget.hpp"
#include "infrastructure/network/factory/default_stream_factory.h"
#include "infrastructure/network/transport/dial.hpp"
#include "infrastructure/network/transport/stream.h"
#include "support/fmt.hpp"

namespace dns {
namespace {
constexpr std::array<unsigned char, 4> ALPN_DOT = {3, 'd', 'o', 't'};

[[nodiscard]] domain::DnsErrorInfo map_dial_failure(const net::DialFailure failure) {
    if (failure.empty) {
        return {domain::DnsError::CONNECTION, "No DoT address"};
    }
    if (failure.timed_out) {
        return {domain::DnsError::RETRY, "DoT connection timed out"};
    }
    return {domain::DnsError::CONNECTION, "DoT connection failed"};
}

[[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> exchange_dns(
    net::Stream& stream, const std::span<const std::uint8_t> query, const std::span<const std::uint8_t> framed) {
    auto response = co_await detail::exchange_framed_stream(stream, framed, "DoT");
    if (!response) {
        co_return std::unexpected(std::move(response.error()));
    }
    if (auto valid = Validator::validate_complete_response(query, *response, "DoT server"); !valid) {
        co_return std::unexpected(std::move(valid.error()));
    }
    co_return std::move(*response);
}
}  // namespace

DotResolver::DotResolver(std::string host, const std::uint16_t port, EndpointOptions options)
    : host_(std::move(host)), port_(port), options_(std::move(options)) {
    if (host_.empty() || host_.find('\0') != std::string::npos || port_ == 0) {
        throw std::invalid_argument("DoT endpoint requires a host and a nonzero port");
    }
    options_.tls.alpn_proto.assign(ALPN_DOT.begin(), ALPN_DOT.end());
    options_.tls = net::resolve_sni(std::move(options_.tls), host_);
}

DotResolver::~DotResolver() {
    drop_stream();
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DotResolver::query(
    std::string host, const domain::RecordKind kind) {
    auto guard = co_await mutex_.lock();
    co_return co_await detail::bounded_query([this, &host, kind]() { return query_once(host, kind); }, options_.policy);
}

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> DotResolver::query_once(
    std::string host, const domain::RecordKind kind) {
    try {
        if (close_requested_) {
            close_requested_ = false;
            drop_stream();
        }
        auto query_bytes = try_build_padded_query(host, Util::type_to_record_type(kind));
        if (!query_bytes) {
            co_return std::unexpected(std::move(query_bytes.error()));
        }
        const auto framed = frame_message(*query_bytes);
        if (!framed) {
            co_return std::unexpected(
                domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, "DoT query exceeds the framing limit"});
        }
        const bool reused = stream_ != nullptr && stream_->connected();
        if (auto ready = co_await ensure_stream(); !ready) {
            drop_stream();
            co_return std::unexpected(std::move(ready.error()));
        }
        auto response = co_await exchange_dns(*stream_, *query_bytes, *framed);
        if (!response) {
            const bool repair = reused && response.error().code == domain::DnsError::CONNECTION;
            drop_stream();
            if (!repair) {
                co_return std::unexpected(std::move(response.error()));
            }
            if (auto ready = co_await ensure_stream(); !ready) {
                co_return std::unexpected(std::move(ready.error()));
            }
            response = co_await exchange_dns(*stream_, *query_bytes, *framed);
            if (!response) {
                drop_stream();
                co_return std::unexpected(std::move(response.error()));
            }
        }
        if (close_requested_) {
            close_requested_ = false;
            drop_stream();
        }
        SPDLOG_TRACE(R"(Resolver #{} query succeeded ({} bytes) for "{}")", id(), response->size(), host);
        co_return std::move(*response);
    } catch (const coro::Cancelled&) {
        drop_stream();
        throw;
    } catch (...) {
        drop_stream();
        throw;
    }
}

coro::Task<std::expected<void, domain::DnsErrorInfo>> DotResolver::ensure_stream() {
    if (stream_ && !stream_->connected()) {
        drop_stream();
    }
    if (stream_) {
        co_return {};
    }
    auto resolved = options_.resolve
                        ? co_await options_.resolve(host_, std::nullopt)
                        : co_await bootstrap_resolve(host_, std::nullopt, options_.bootstrap_dns, options_.policy);
    if (!resolved) {
        co_return std::unexpected(domain::DnsErrorInfo{
            domain::DnsError::CONNECTION,
            fmt::format(R"(DoT endpoint "{}" resolution failed: {})", host_, resolved.error().message)});
    }
    net::DefaultStreamFactory fallback;
    net::StreamFactory& factory = options_.factory ? *options_.factory : fallback;
    auto dialed =
        co_await net::dial_first(*resolved, options_.policy.connect_budget, [&](const domain::InetAddress& address) {
            return factory.create_tls(address, port_, options_.connect, options_.tls, options_.tls_context);
        });
    if (!dialed) {
        co_return std::unexpected(map_dial_failure(dialed.error()));
    }
    stream_ = std::move(*dialed);
    co_return {};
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
