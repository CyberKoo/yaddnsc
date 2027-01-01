//
// dns — bootstrap name resolution over the coroutine transport.
//

#include "bootstrap.h"

#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include "coro/bounded_race.hpp"
#include "coro/nursery.hpp"
#include "coro/scope.hpp"
#include "coro/with_nursery.hpp"
#include "domain/config/dns_config.h"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error.h"
#include "domain/network/address_family.h"
#include "infrastructure/dns/codec/parser.h"
#include "infrastructure/dns/codec/query_util.hpp"
#include "infrastructure/dns/codec/util.hpp"
#include "infrastructure/dns/endpoint/error_policy.h"
#include "infrastructure/dns/transport/exchange.h"
#include "infrastructure/logging/level_enabled.h"
#include "support/fmt.hpp"
#include "support/redact.hpp"

namespace dns {

net::HostResolver make_bootstrap_resolver(std::vector<domain::DnsServer> servers, Policy policy) {
    return [servers = std::move(servers), policy](std::string host, std::optional<domain::AddressFamily> family) {
        return bootstrap_resolve(std::move(host), family, servers, policy);
    };
}

namespace {

/// Outcome of resolving one record kind.
struct KindResult {
    domain::RecordKind kind;
    std::vector<domain::InetAddress> addresses;
    /// Diagnosis of a run that ended with no address. It names `host` because
    /// with_host() passes NODATA through unchanged instead of naming it twice.
    domain::DnsErrorInfo error;

    KindResult(const std::string_view host, domain::RecordKind record_kind)
        : kind(record_kind),
          error{domain::DnsError::NODATA, fmt::format(R"(DNS lookup for "{}" returned no records)", host)} {}
};

/// One server attempt is the translation boundary; the scheduler handles errors.
///
/// Plain fields instead of `std::expected`: GCC 16 on aarch64 at -O3 mis-reads
/// a moved `expected<vector<InetAddress>, DnsErrorInfo>` inside the
/// `run_bounded_race` coroutine frame as maybe-uninitialized. Successful
/// attempts always carry non-empty `addresses` (empty answers become NODATA).
struct ServerResult {
    std::size_t index = 0;
    std::vector<domain::InetAddress> addresses;
    domain::DnsErrorInfo error;
};

[[nodiscard]] coro::Task<ServerResult> query_server(std::string host, domain::RecordKind kind, domain::DnsServer server,
                                                    std::size_t index, Policy policy) {
    const auto address = domain::InetAddress::parse(server.address);
    if (!address || server.port == 0) {
        // A bootstrap server must be an IP literal with a nonzero port — a
        // config defect for this entry; the remaining servers can still answer.
        // Warn at warn level: the race loop below records the failure only at
        // debug level, and a skipped server is worth seeing without it.
        const auto redacted = support::redacted_uri_credentials(server.address);
        const std::string_view defect =
            address ? "must use a nonzero port" : "must be an IP literal with a nonzero port";
        SPDLOG_WARN(R"(Skipping bootstrap DNS server "{}": {})", redacted, defect);
        co_return ServerResult{index,
                               {},
                               domain::DnsErrorInfo{domain::DnsError::CONFIG,
                                                    fmt::format(R"(Bootstrap DNS server "{}" {})", redacted, defect)}};
    }
    auto query = build_query(host, to_record_type(kind));
    if (!query) {
        co_return ServerResult{index, {}, std::move(query.error())};
    }
    auto response = co_await detail::query_classic(*address, server.port, *query, policy);
    if (!response) {
        co_return ServerResult{index, {}, std::move(response.error())};
    }
    auto addresses = extract_address_answers(*response, host, kind);
    if (!addresses) {
        co_return ServerResult{index, {}, std::move(addresses.error())};
    }
    co_return ServerResult{index, std::move(*addresses), {}};
}

/// Race a bounded set of servers, replacing each failed candidate immediately.
/// Unlike Dispatcher, bootstrap returns typed addresses and never retries a
/// server within this lookup. Both paths reuse the classic wire exchange and
/// the shared ErrorAccumulator precedence rules.
[[nodiscard]] coro::Task<KindResult> resolve_kind(std::string host, const domain::RecordKind kind,
                                                  std::vector<domain::DnsServer> servers, Policy policy) {
    KindResult result{host, kind};
    ErrorAccumulator errors{servers.size()};
    co_await coro::run_bounded_race<ServerResult>(
        servers.size(), policy.max_concurrent,
        [&host, kind, &servers, policy](const std::size_t index) {
            return query_server(host, kind, servers[index], index, policy);
        },
        [&result, &errors, &servers, &host, kind](ServerResult attempt) -> bool {
            if (!attempt.addresses.empty()) {
                result.addresses = std::move(attempt.addresses);
                return true;
            }
            auto error = std::move(attempt.error);
            const auto& server = servers[attempt.index];
            if (error.code == domain::DnsError::NODATA) {
                if (logging::level_enabled(spdlog::level::trace)) {
                    SPDLOG_TRACE(R"(Bootstrap DNS {} lookup for "{}" via {}:{} returned no records)",
                                 magic_enum::enum_name(kind), host, support::redacted_uri_credentials(server.address),
                                 server.port);
                }
            } else if (error.code == domain::DnsError::NX_DOMAIN) {
                if (logging::level_enabled(spdlog::level::trace)) {
                    SPDLOG_TRACE(R"(Bootstrap DNS {} lookup for "{}" via {}:{} returned NXDOMAIN)",
                                 magic_enum::enum_name(kind), host, support::redacted_uri_credentials(server.address),
                                 server.port);
                }
            } else if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG(R"(Bootstrap DNS {} lookup for "{}" via {}:{} failed: {})", magic_enum::enum_name(kind),
                             host, support::redacted_uri_credentials(server.address), server.port, error.message);
            }
            const bool definitive = is_definitive(error.code);
            errors.record(attempt.index, std::move(error));
            return definitive;
        });
    if (result.addresses.empty() && !errors.empty()) {
        result.error = errors.best(host, /*append_negative_summary=*/false);
    }
    co_return result;
}

/// Attach the one fact a per-server error cannot carry: the name being
/// resolved. Transport failures (RETRY/CONNECTION) carry per-server detail —
/// server, port, budget — that is logged at the failure point, so here they
/// collapse to the bare summary. Messages that already name the host
/// (NXDOMAIN, NODATA) pass through unchanged instead of naming it twice.
[[nodiscard]] domain::DnsErrorInfo with_host(const std::string_view host, domain::DnsErrorInfo error) {
    switch (error.code) {
        case domain::DnsError::RETRY:
        case domain::DnsError::CONNECTION:
            error.message = fmt::format(R"(Cannot resolve "{}")", host);
            break;
        case domain::DnsError::NX_DOMAIN:
        case domain::DnsError::NODATA:
            break;
        default:
            error.message = fmt::format(R"(Cannot resolve "{}": {})", host, error.message);
            break;
    }
    return error;
}

void log_resolved_addresses(const std::string_view host, const std::optional<domain::RecordKind> kind,
                            const std::vector<domain::InetAddress>& addresses) {
    if (!logging::level_enabled(spdlog::level::debug)) {
        return;
    }
    std::vector<std::string> formatted;
    formatted.reserve(addresses.size());
    for (const auto& address : addresses) {
        formatted.push_back(address.to_string());
    }
    if (kind.has_value()) {
        SPDLOG_DEBUG(R"(Bootstrap DNS resolved {} "{}" to {})", magic_enum::enum_name(*kind), host,
                     fmt::join(formatted, ", "));
    } else {
        SPDLOG_DEBUG(R"(Bootstrap DNS resolved "{}" to {})", host, fmt::join(formatted, ", "));
    }
}

}  // namespace

coro::Task<std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo>> bootstrap_resolve(
    std::string host, const std::optional<domain::AddressFamily> family, std::vector<domain::DnsServer> servers,
    Policy policy) {
    if (policy.max_concurrent == 0) {
        co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONFIG, "DNS concurrency must be positive"});
    }
    if (const auto literal = domain::InetAddress::parse(host)) {
        if (family && literal->get_family() != *family) {
            // The literal contradicts the family the caller asked for: a local
            // parameter mismatch, not a name that exists without the records.
            co_return std::unexpected(domain::DnsErrorInfo{
                domain::DnsError::CONFIG,
                fmt::format(R"(IP literal "{}" does not match the requested address family)", host)});
        }
        co_return std::vector<domain::InetAddress>{*literal};
    }
    if (servers.empty()) {
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::CONFIG,
                                 fmt::format(R"(Cannot resolve "{}": no bootstrap DNS servers are configured)", host)});
    }

    if (host.empty()) {
        host = ".";
    }
    if (family.has_value()) {
        const auto kind = *family == domain::AddressFamily::IPV4 ? domain::RecordKind::A : domain::RecordKind::AAAA;
        auto result = co_await resolve_kind(host, kind, std::move(servers), policy);
        if (result.addresses.empty()) {
            SPDLOG_DEBUG(R"(Bootstrap DNS {} lookup for "{}" failed: {})", magic_enum::enum_name(kind), host,
                         domain::error_to_str(result.error.code));
            co_return std::unexpected(with_host(host, std::move(result.error)));
        }
        log_resolved_addresses(host, kind, result.addresses);
        co_return std::move(result.addresses);
    }

    // Once one family succeeds, collect the other within the policy window. A silent
    // family must not discard an address we can already connect to. The nursery
    // cancels and joins unfinished children; ancestor cancellation propagates.
    KindResult ipv4{host, domain::RecordKind::A};
    KindResult ipv6{host, domain::RecordKind::AAAA};
    co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
        group.spawn(resolve_kind(host, domain::RecordKind::A, servers, policy));
        group.spawn(resolve_kind(host, domain::RecordKind::AAAA, std::move(servers), policy));
        const auto collect = [&](KindResult result) {
            const bool usable = !result.addresses.empty();
            (result.kind == domain::RecordKind::A ? ipv4 : ipv6) = std::move(result);
            return usable;
        };
        auto first = co_await group.next<KindResult>();
        if (!first) {
            co_return;
        }
        const bool usable = collect(std::move(first->value()));
        if (!usable) {
            if (auto second = co_await group.next<KindResult>()) {
                collect(std::move(second->value()));
            }
            co_return;
        }
        [[maybe_unused]] auto window =
            co_await coro::with_timeout(policy.family_collection_window, [&]() -> coro::Task<void> {
                if (auto second = co_await group.next<KindResult>()) {
                    collect(std::move(second->value()));
                }
            });
        group.cancel();
    });

    if (ipv4.addresses.empty() && ipv6.addresses.empty()) {
        auto& chosen =
            dns::error_priority(ipv4.error.code) >= dns::error_priority(ipv6.error.code) ? ipv4.error : ipv6.error;
        SPDLOG_DEBUG(R"(Bootstrap DNS lookup for "{}" failed: {})", host, domain::error_to_str(chosen.code));
        co_return std::unexpected(with_host(host, std::move(chosen)));
    }
    if (ipv4.addresses.empty()) {
        log_resolved_addresses(host, std::nullopt, ipv6.addresses);
        co_return std::move(ipv6.addresses);
    }
    auto addresses = std::move(ipv4.addresses);
    if (!ipv6.addresses.empty()) {
        addresses.reserve(addresses.size() + ipv6.addresses.size());
        addresses.insert(addresses.end(), ipv6.addresses.begin(), ipv6.addresses.end());
    }
    log_resolved_addresses(host, std::nullopt, addresses);
    co_return addresses;
}

}  // namespace dns
