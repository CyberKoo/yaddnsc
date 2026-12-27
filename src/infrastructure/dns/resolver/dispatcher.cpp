//
// dns — resolver dispatcher.
//

#include "dispatcher.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <map>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include "coro/bounded_race.hpp"
#include "coro/cancel_scope.h"
#include "coro/cancelled.h"
#include "coro/sleep.hpp"
#include "domain/error/dns_error.h"
#include "infrastructure/dns/codec/builder.h"
#include "infrastructure/dns/codec/parser.h"
#include "infrastructure/dns/codec/types.h"
#include "infrastructure/dns/codec/util.hpp"
#include "infrastructure/dns/resolver/resolver.h"
#include "infrastructure/logging/level_enabled.h"
#include "support/fmt.hpp"
#include "support/random_engine.hpp"

namespace domain {
enum class RecordKind;
}  // namespace domain

namespace dns {
namespace {

/// Outcome of one backend attempt.
struct Attempt {
    Resolver* backend = nullptr;  // Borrowed from the dispatcher; groups join before its destruction.
    std::uint64_t id = 0;
    bool ok = false;
    std::vector<std::string> records;
    domain::DnsErrorInfo error{domain::DnsError::UNKNOWN, "unclassified DNS failure"};
};

/// Query one backend, parse the answer and classify the RCODE.
[[nodiscard]] coro::Task<Attempt> attempt_one(Resolver& resolver, std::string host, const domain::RecordKind kind) {
    Attempt attempt;
    attempt.backend = &resolver;
    attempt.id = resolver.id();
    try {
        auto raw = co_await resolver.query(host, kind);
        if (!raw) {
            attempt.error = std::move(raw.error());
            co_return attempt;
        }

        auto parsed = dns::RecordParser::parse_strings(*raw, host, dns::Util::type_to_record_type(kind));
        if (!parsed) {
            attempt.error = std::move(parsed.error());
        } else if (auto error = dns::Util::rcode_error(parsed->rcode, host)) {
            attempt.error = std::move(*error);
        } else if (!parsed->records.empty()) {
            attempt.ok = true;
            attempt.records = std::move(parsed->records);
        } else {
            attempt.error = domain::DnsErrorInfo{
                domain::DnsError::NODATA, fmt::format(R"(DNS lookup for "{}" returned no usable records)", host)};
        }
        co_return attempt;
    } catch (const coro::Cancelled&) {
        // Race losers unwind here when the winner cancels the scope. Trace and
        // rethrow: cancellation is control flow, and this line is the only
        // record that the losing upstream was discarded, not stuck.
        SPDLOG_TRACE(R"(Resolver #{} cancelled while querying "{}")", attempt.id, host);
        throw;
    }
}

/// The same failure precedence applies to sequential and concurrent searches.
class BatchErrors {
public:
    void note(const std::uint64_t id, domain::DnsErrorInfo error) {
        // A recovery result supersedes that backend's earlier transient failure.
        errors_.insert_or_assign(id, std::move(error));
    }

    [[nodiscard]] domain::DnsErrorInfo best(const std::string_view host) const {
        if (errors_.empty())
            return {domain::DnsError::UNKNOWN, fmt::format(R"(No resolver reported a diagnosis for "{}")", host)};
        const domain::DnsErrorInfo* chosen = &errors_.begin()->second;
        std::size_t nxdomains = 0;
        std::size_t nodata = 0;
        for (const auto& entry : errors_) {
            const auto& error = entry.second;
            nxdomains += error.code == domain::DnsError::NX_DOMAIN ? 1U : 0U;
            nodata += error.code == domain::DnsError::NODATA ? 1U : 0U;
            if (dns::error_priority(error.code) > dns::error_priority(chosen->code))
                chosen = &error;
        }
        auto result = *chosen;
        if ((nxdomains != 0 && result.code != domain::DnsError::NX_DOMAIN) ||
            (nodata != 0 && result.code != domain::DnsError::NODATA)) {
            result.message += fmt::format("; negative responses: NXDOMAIN={}, NODATA={}", nxdomains, nodata);
        }
        return result;
    }

private:
    std::map<std::uint64_t, domain::DnsErrorInfo> errors_;
};

/// Race every backend within the injected concurrency limit.
///
/// The first answer wins and cancels the in-flight losers; every transient
/// failure frees its slot and launches the next backend at once instead of
/// waiting for a whole wave to settle. Negative answers and endpoint failures
/// free slots too; only INVALID_QUERY ends the search without a positive answer.
[[nodiscard]] coro::Task<std::expected<std::vector<std::string>, domain::DnsErrorInfo>> run_concurrent_race(
    const std::span<Resolver* const> resolvers, const std::string_view host, const domain::RecordKind kind,
    BatchErrors& errors, std::vector<Resolver*>& retry, const std::size_t max_concurrent) {
    std::optional<std::vector<std::string>> winner;

    co_await coro::run_bounded_race<Attempt>(
        resolvers.size(), max_concurrent,
        [resolvers, host, kind](const std::size_t index) {
            return attempt_one(*resolvers[index], std::string{host}, kind);
        },
        [&winner, &errors, &retry, host](Attempt attempt) -> bool {
            [[maybe_unused]] const std::string_view trace_host = host;
            if (attempt.ok) {
                SPDLOG_TRACE(R"(Resolver #{} returned {} record(s) for "{}")", attempt.id, attempt.records.size(),
                             trace_host);
                winner = std::move(attempt.records);
                return true;
            }

            const auto code = attempt.error.code;
            errors.note(attempt.id, std::move(attempt.error));
            if (detail::is_definitive(code)) {
                SPDLOG_TRACE(R"(Resolver #{} failed for "{}": {})", attempt.id, trace_host, domain::error_to_str(code));
                return true;
            }
            // NXDOMAIN is a negative answer, not a backend failure, and
            // error_to_str() spells it out verbosely — name it plainly.
            SPDLOG_TRACE(
                R"(Resolver #{} returned {} for "{}")", attempt.id,
                code == domain::DnsError::NX_DOMAIN ? std::string_view{"NXDOMAIN"} : domain::error_to_str(code),
                trace_host);
            if (code == domain::DnsError::CONNECTION || code == domain::DnsError::RETRY) {
                retry.push_back(attempt.backend);
            }
            return false;
        });

    if (winner.has_value()) {
        co_return std::move(*winner);
    }

    co_return std::unexpected(errors.best(host));
}

/// Walk backends in order; stop on any answer or definitive failure.
[[nodiscard]] coro::Task<std::expected<std::vector<std::string>, domain::DnsErrorInfo>> run_sequential(
    const std::span<Resolver* const> order, const std::string_view host, const domain::RecordKind kind,
    BatchErrors& errors, std::vector<Resolver*>& retry) {
    for (Resolver* resolver : order) {
        auto attempt = co_await attempt_one(*resolver, std::string{host}, kind);
        const auto id = attempt.id;
        if (attempt.ok) {
            if (attempt.records.size() > 1) {
                SPDLOG_DEBUG(R"(Resolver #{} resolved "{}" to {} addresses)", id, host, attempt.records.size());
            }
            // fmt::join copies the records into a temporary — build it only for a written record.
            if (logging::level_enabled(spdlog::level::trace)) {
                SPDLOG_TRACE(R"(Fallback resolver #{} returned {} record(s) for "{}": {})", id, attempt.records.size(),
                             host, fmt::join(attempt.records, ", "));
            }
            co_return std::move(attempt.records);
        }

        const auto code = attempt.error.code;
        SPDLOG_TRACE(R"(Fallback resolver #{} failed for "{}": {})", id, host, domain::error_to_str(code));
        if (detail::is_definitive(code)) {
            co_return std::unexpected(std::move(attempt.error));
        }
        errors.note(attempt.id, std::move(attempt.error));
        if (code == domain::DnsError::CONNECTION || code == domain::DnsError::RETRY)
            retry.push_back(resolver);
        SPDLOG_TRACE(R"(Fallback resolver #{} could not answer, moving to next)", id);
    }
    auto last = errors.best(host);
    if (order.size() > 1) {
        if (last.code == domain::DnsError::NODATA) {
            // NOERROR without answers is the state of every name before its
            // first DDNS update, so it is an answer rather than a failure.
            SPDLOG_TRACE(R"(All {} fallback resolver(s) returned no records for "{}")", order.size(), host);
        } else {
            SPDLOG_DEBUG(R"(All {} fallback resolver(s) failed for "{}": {})", order.size(), host,
                         domain::error_to_str(last.code));
        }
    }
    co_return std::unexpected(std::move(last));
}

}  // namespace

Dispatcher::Dispatcher(std::vector<std::unique_ptr<Resolver>> resolvers, const domain::ResolverStrategy strategy,
                       Policy policy)
    : resolvers_(std::move(resolvers)), strategy_(strategy), policy_(policy) {
    if (policy_.max_concurrent == 0)
        throw std::invalid_argument("DNS concurrency must be positive");
    for (std::size_t i = 0; i < resolvers_.size(); ++i) {
        resolvers_[i]->set_id(i + 1);
    }
}

Dispatcher::~Dispatcher() = default;

coro::Task<std::expected<std::vector<std::string>, domain::DnsErrorInfo>> Dispatcher::resolve(
    std::string host, const domain::RecordKind kind) {
    if (resolvers_.empty()) {
        co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONFIG, "no DNS resolvers are configured"});
    }

    if (host.empty())
        host = ".";  // Root name, not the parser's unfiltered diagnostic mode.
    // Validate local input without entropy and without serializing a packet that
    // is never sent: the wire layer answers whether the question could be built.
    // Actual backends acquire secure IDs and translate entropy failure to
    // CONNECTION, so they participate in the same failover/retry policy as other
    // operations.
    if (auto valid = validate_query_name(host, Util::type_to_record_type(kind)); !valid) {
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, std::move(valid.error().reason)});
    }

    if (resolvers_.size() == 1) {
        co_return co_await run_single(std::move(host), kind, policy_.max_retries, policy_.retry_backoff);
    }

    std::vector<Resolver*> all;
    all.reserve(resolvers_.size());
    for (const auto& resolver : resolvers_) {
        all.push_back(resolver.get());
    }

    if (strategy_ == domain::ResolverStrategy::SHUFFLE)
        std::ranges::shuffle(all, support::random::engine());
    BatchErrors errors;
    // Exhaust alternatives first. At most one recovery round for transient
    // failures, never for malformed/negative answers. Ancestor budgets still
    // cancel long candidate lists; no nested backend retry multiplication.
    for (std::uint32_t round = 0;; ++round) {
        std::vector<Resolver*> retry;
        auto result = strategy_ == domain::ResolverStrategy::CONCURRENT
                          ? co_await run_concurrent_race(all, host, kind, errors, retry, policy_.max_concurrent)
                          : co_await run_sequential(all, host, kind, errors, retry);
        if (result || detail::is_definitive(result.error().code) || retry.empty() ||
            round >= std::min(policy_.max_retries, 1U)) {
            co_return result;
        }
        co_await coro::sleep_for(policy_.retry_backoff);
        all = std::move(retry);
    }
}

coro::Task<std::expected<std::vector<std::string>, domain::DnsErrorInfo>> Dispatcher::run_single(
    std::string host, const domain::RecordKind kind, const std::uint32_t max_retries,
    const std::chrono::milliseconds backoff) {
    for (std::uint32_t attempt_index = 0;; ++attempt_index) {
        auto attempt = co_await attempt_one(*resolvers_.front(), host, kind);
        if (attempt.ok) {
            if (attempt.records.size() > 1) {
                SPDLOG_DEBUG(R"(Domain "{}" resolved to {} addresses)", host, attempt.records.size());
            }
            co_return std::move(attempt.records);
        }
        if (!detail::is_retryable(attempt.error.code) || attempt_index >= max_retries) {
            if (attempt.error.code == domain::DnsError::NODATA) {
                SPDLOG_TRACE(R"(DNS lookup for "{}" returned no records)", host);
            } else {
                SPDLOG_DEBUG(R"(DNS lookup for "{}" ({}) failed after {} retries: {})", host,
                             magic_enum::enum_name(kind), attempt_index, domain::error_to_str(attempt.error.code));
            }
            co_return std::unexpected(std::move(attempt.error));
        }

        SPDLOG_DEBUG(R"(Retrying DNS lookup for "{}" (attempt {}))", host, attempt_index + 1);

        // Backoff is a cancellable sleep: a cancelled scope aborts the wait and
        // the query, with no thread and no derived cancellation domain.
        co_await coro::sleep_for(backoff * (attempt_index + 1));
    }
}

}  // namespace dns
