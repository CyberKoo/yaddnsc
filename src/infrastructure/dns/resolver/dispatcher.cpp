//
// dns — resolver dispatcher.
//

#include "dispatcher.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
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
#include "coro/cancelled.h"
#include "coro/now.hpp"
#include "coro/sleep.hpp"
#include "domain/error/dns_error.h"
#include "infrastructure/dns/codec/builder.h"
#include "infrastructure/dns/codec/parser.h"
#include "infrastructure/dns/endpoint/error_policy.h"
#include "infrastructure/dns/resolver/resolver.h"
#include "infrastructure/logging/level_enabled.h"
#include "support/random_engine.hpp"

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
#include "support/fmt.hpp"
#endif

namespace domain {
enum class RecordKind;
}  // namespace domain

namespace dns {
namespace {

/// Borrowed reference to one backend and its dispatcher slot index.
struct Candidate {
    std::size_t slot{0};
    Resolver* backend{nullptr};
};

/// Outcome of one backend attempt.
struct Attempt {
    Candidate candidate{};
    std::uint64_t id{0};
    bool ok{false};
    std::vector<std::string> records;
    domain::DnsErrorInfo error{domain::DnsError::UNKNOWN, "unclassified DNS failure"};
};

/// Observed health signal for one backend slot during a round.
struct HealthUpdate {
    std::size_t slot{0};
    bool healthy{true};
};

/// Result of executing one round over a candidate list.
struct RoundOutcome {
    std::optional<std::vector<std::string>> winner;
    std::optional<domain::DnsErrorInfo> stop_error;
    std::vector<Candidate> retry;
    std::vector<HealthUpdate> health_updates;
};

[[nodiscard]] std::string_view sequential_label(const domain::ResolverStrategy strategy,
                                                const std::size_t total_backends) noexcept {
    if (total_backends == 1) {
        return "Resolver";
    }
    switch (strategy) {
        case domain::ResolverStrategy::SHUFFLE:
            return "Shuffled resolver";
        case domain::ResolverStrategy::FALLBACK:
            return "Fallback resolver";
        case domain::ResolverStrategy::CONCURRENT:
            return "Resolver";
    }
    std::unreachable();
}

/// Query one backend, parse the answer, classify RCODE, and unwrap records.
[[nodiscard]] coro::Task<Attempt> attempt_one(const Candidate candidate, std::string host,
                                              const domain::RecordKind kind) {
    Attempt attempt;
    attempt.candidate = candidate;
    attempt.id = candidate.backend->id();
    try {
        auto raw = co_await candidate.backend->query(host, kind);
        if (!raw) {
            attempt.error = std::move(raw.error());
            co_return attempt;
        }
        auto answers = extract_formatted_answers(*raw, host, kind);
        if (!answers) {
            attempt.error = std::move(answers.error());
        } else {
            attempt.ok = true;
            attempt.records = std::move(*answers);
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

/// True when this failure stops the current round immediately without trying
/// additional candidates or entering a recovery round.
[[nodiscard]] constexpr bool stops_search(const domain::DnsError code, const Policy& policy) noexcept {
    return is_definitive(code) || (!policy.failover_on_negative && is_negative_answer(code));
}

/// Shared settlement for one completed attempt (used by both concurrent and
/// sequential rounds). Returns true when the round should stop immediately.
[[nodiscard]] bool settle_attempt(Attempt attempt, const std::string_view host, const std::string_view label,
                                  const Policy& policy, ErrorAccumulator& errors, RoundOutcome& outcome) {
    [[maybe_unused]] const std::string_view trace_host = host;
    [[maybe_unused]] const std::string_view trace_label = label;
    if (attempt.ok) {
        outcome.health_updates.push_back(HealthUpdate{.slot = attempt.candidate.slot, .healthy = true});
        if (attempt.records.size() > 1) {
            SPDLOG_DEBUG(R"({} #{} resolved "{}" to {} addresses)", trace_label, attempt.id, trace_host,
                         attempt.records.size());
        }
        if (logging::level_enabled(spdlog::level::trace)) {
            SPDLOG_TRACE(R"({} #{} returned {} record(s) for "{}": {})", trace_label, attempt.id,
                         attempt.records.size(), trace_host, fmt::join(attempt.records, ", "));
        }
        outcome.winner = std::move(attempt.records);
        return true;
    }

    const auto code = attempt.error.code;
    outcome.health_updates.push_back(HealthUpdate{.slot = attempt.candidate.slot, .healthy = !is_retryable(code)});
    if (stops_search(code, policy)) {
        SPDLOG_TRACE(R"({} #{} ended lookup for "{}": {})", trace_label, attempt.id, trace_host,
                     domain::error_to_str(code));
        errors.record(attempt.candidate.slot, attempt.error);
        outcome.stop_error = std::move(attempt.error);
        return true;
    }

    SPDLOG_TRACE(R"({} #{} returned {} for "{}")", trace_label, attempt.id,
                 code == domain::DnsError::NX_DOMAIN ? std::string_view{"NXDOMAIN"} : domain::error_to_str(code),
                 trace_host);
    errors.record(attempt.candidate.slot, std::move(attempt.error));
    if (is_retryable(code)) {
        outcome.retry.push_back(attempt.candidate);
    }
    return false;
}

/// Race every candidate within the injected concurrency limit.
[[nodiscard]] coro::Task<RoundOutcome> run_concurrent_round(const std::span<const Candidate> candidates,
                                                            const std::string_view host, const domain::RecordKind kind,
                                                            const Policy& policy, ErrorAccumulator& errors) {
    RoundOutcome outcome;
    co_await coro::run_bounded_race<Attempt>(
        candidates.size(), policy.max_concurrent,
        [candidates, host, kind](const std::size_t index) {
            return attempt_one(candidates[index], std::string{host}, kind);
        },
        [&outcome, &errors, &policy, host](Attempt attempt) -> bool {
            return settle_attempt(std::move(attempt), host, "Resolver", policy, errors, outcome);
        });
    co_return outcome;
}

/// Walk candidates sequentially until an answer or stopping error is observed.
[[nodiscard]] coro::Task<RoundOutcome> run_sequential_round(const std::span<const Candidate> candidates,
                                                            const std::string_view host, const domain::RecordKind kind,
                                                            const std::string_view label, const Policy& policy,
                                                            ErrorAccumulator& errors) {
    RoundOutcome outcome;
    for (const Candidate candidate : candidates) {
        auto attempt = co_await attempt_one(candidate, std::string{host}, kind);
        [[maybe_unused]] const auto id = attempt.id;
        if (settle_attempt(std::move(attempt), host, label, policy, errors, outcome)) {
            co_return outcome;
        }
        if (candidates.size() > 1) {
            SPDLOG_TRACE(R"({} #{} could not answer, moving to next)", label, id);
        }
    }
    co_return outcome;
}

}  // namespace

Dispatcher::Dispatcher(std::vector<std::unique_ptr<Resolver>> resolvers, const domain::ResolverStrategy strategy,
                       Policy policy)
    : resolvers_(std::move(resolvers)), unhealthy_until_(resolvers_.size(), coro::TimePoint{}), strategy_(strategy),
      policy_(policy) {
    if (policy_.max_concurrent == 0) {
        throw std::invalid_argument("DNS concurrency must be positive");
    }
    for (std::size_t i = 0; i < resolvers_.size(); ++i) {
        resolvers_[i]->set_id(i + 1);
    }
}

Dispatcher::~Dispatcher() = default;

void Dispatcher::note_health(const std::size_t slot, const bool healthy, const coro::TimePoint now) noexcept {
    if (policy_.failure_cooldown.count() <= 0 || slot >= unhealthy_until_.size()) {
        return;
    }
    unhealthy_until_[slot] = healthy ? coro::TimePoint{} : now + policy_.failure_cooldown;
}

coro::Task<std::expected<std::vector<std::string>, domain::DnsErrorInfo>> Dispatcher::resolve(
    std::string host, const domain::RecordKind kind) {
    if (resolvers_.empty()) {
        co_return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONFIG, "no DNS resolvers are configured"});
    }

    if (host.empty()) {
        host = ".";  // Root name, not the parser's unfiltered diagnostic mode.
    }
    // Validate local input without entropy and without serializing a packet that
    // is never sent: the wire layer answers whether the question could be built.
    if (auto valid = validate_query_name(host); !valid) {
        co_return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, std::move(valid.error().reason)});
    }

    const bool single_backend = resolvers_.size() == 1;
    std::vector<Candidate> candidates;
    candidates.reserve(resolvers_.size());
    for (std::size_t i = 0; i < resolvers_.size(); ++i) {
        candidates.push_back(Candidate{.slot = i, .backend = resolvers_[i].get()});
    }

    if (!single_backend && strategy_ == domain::ResolverStrategy::SHUFFLE) {
        std::ranges::shuffle(candidates, support::random::engine());
    }

    const bool track_health = policy_.failure_cooldown.count() > 0;
    if (!single_backend && track_health) {
        const auto now = co_await coro::current_time();
        std::ranges::stable_partition(candidates,
                                      [this, now](const Candidate& c) { return unhealthy_until_[c.slot] <= now; });
    }

    // Single backend retries up to max_retries with linear backoff.
    // Multiple backends exhaust alternatives first, then run at most
    // min(max_retries, max_recovery_rounds) recovery rounds for transient failures.
    const std::uint32_t max_retry_rounds =
        single_backend ? policy_.max_retries : std::min(policy_.max_retries, policy_.max_recovery_rounds);
    const std::string_view seq_label = sequential_label(strategy_, resolvers_.size());

    ErrorAccumulator errors{resolvers_.size()};
    for (std::uint32_t round = 0;; ++round) {
        auto outcome = (!single_backend && strategy_ == domain::ResolverStrategy::CONCURRENT && candidates.size() > 1)
                           ? co_await run_concurrent_round(candidates, host, kind, policy_, errors)
                           : co_await run_sequential_round(candidates, host, kind, seq_label, policy_, errors);

        if (track_health && !outcome.health_updates.empty()) {
            const auto now = co_await coro::current_time();
            for (const auto& update : outcome.health_updates) {
                note_health(update.slot, update.healthy, now);
            }
        }

        if (outcome.winner.has_value()) {
            co_return std::move(*outcome.winner);
        }
        if (outcome.stop_error.has_value()) {
            co_return std::unexpected(std::move(*outcome.stop_error));
        }
        if (outcome.retry.empty() || round >= max_retry_rounds) {
            auto diagnosis = errors.best(host, /*append_negative_summary=*/!single_backend);
            if (diagnosis.code == domain::DnsError::NODATA) {
                SPDLOG_TRACE(R"(DNS lookup for "{}" returned no records)", host);
            } else if (single_backend) {
                SPDLOG_DEBUG(R"(DNS lookup for "{}" ({}) failed after {} retries: {})", host,
                             magic_enum::enum_name(kind), round, domain::error_to_str(diagnosis.code));
            } else {
                SPDLOG_DEBUG(R"(All {} resolver(s) failed for "{}": {})", resolvers_.size(), host,
                             domain::error_to_str(diagnosis.code));
            }
            co_return std::unexpected(std::move(diagnosis));
        }

        if (single_backend) {
            SPDLOG_DEBUG(R"(Retrying DNS lookup for "{}" (attempt {}))", host, round + 1);
        }
        co_await coro::sleep_for(policy_.retry_backoff * (round + 1));
        candidates = std::move(outcome.retry);
    }
}

}  // namespace dns
