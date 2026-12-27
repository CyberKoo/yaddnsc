//
// dns — resolver dispatcher: fallback, shuffle and concurrent strategies.
//
// The concurrent race uses a nursery to bound execution: at most
// the configured concurrency limit queries fly at once; each endpoint failure launches
// the next backend at once, the winner cancels its siblings through a child
// cancel scope, and scope exit still joins and reaps every child (design §3.2).
// Retry backoff is a cancellable sleep, not a thread.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DISPATCHER_H
#define YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DISPATCHER_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <vector>

#include "application/ports/resolver.h"
#include "coro/task.hpp"
#include "coro/time.h"
#include "domain/config/dns_config.h"
#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/endpoint/policy.h"
#include "infrastructure/dns/resolver/resolver.h"

namespace domain {
enum class RecordKind;
}  // namespace domain

namespace dns {

/// Composes resolver backends behind one query operation.
///
/// Ownership: owns the backends.
/// Failure: expected<records, DnsErrorInfo>. INVALID_QUERY alone unconditionally
/// ends a search. Endpoint failures permit all remaining backends; negative
/// answers follow `Policy::failover_on_negative`; the first positive answer
/// wins. Without a positive, precedence is INVALID_QUERY, CONFIG, PARSE,
/// operational failure, NODATA, then NXDOMAIN. Single-backend retry uses linear
/// cancellable backoff up to `Policy::max_retries`. Multiple backends exhaust
/// alternatives first, then allow up to `min(max_retries, max_recovery_rounds)`
/// recovery rounds for transient failures. When `Policy::failure_cooldown > 0`,
/// recently failing backends are demoted to the tail of the candidate order.
/// Input preflight does not acquire entropy. Backend secure-ID failures return
/// CONNECTION and participate in the normal failover/retry policy.
/// Cancellation throws `coro::Cancelled`; children are cancelled and joined.
/// Thread safety: loop-thread only. Multiple resolve() tasks may run
/// concurrently on the loop thread; backends serialize their own sessions and
/// optional cooldown timestamps are mutated strictly on the loop thread.
class Dispatcher final : public app::ResolverPort {
public:
    explicit Dispatcher(std::vector<std::unique_ptr<Resolver>> resolvers,
                        domain::ResolverStrategy strategy = domain::ResolverStrategy::CONCURRENT, Policy policy = {});

    ~Dispatcher() override;

    Dispatcher(const Dispatcher&) = delete;
    Dispatcher& operator=(const Dispatcher&) = delete;
    Dispatcher(Dispatcher&&) = delete;
    Dispatcher& operator=(Dispatcher&&) = delete;

    /// Look `host` up and return the formatted record values according to the
    /// configured strategy and retry/cooldown policy.
    [[nodiscard]] coro::Task<std::expected<std::vector<std::string>, domain::DnsErrorInfo>> resolve(
        std::string host, domain::RecordKind kind) override;

    /// Backend count.
    [[nodiscard]] std::size_t size() const noexcept { return resolvers_.size(); }

    /// Diagnostic id assigned to backend at @p index (0-based).
    [[nodiscard]] std::uint64_t backend_id(std::size_t index) const noexcept { return resolvers_[index]->id(); }

    [[nodiscard]] domain::ResolverStrategy strategy() const noexcept { return strategy_; }

private:
    void note_health(std::size_t slot, bool healthy, coro::TimePoint now) noexcept;

    std::vector<std::unique_ptr<Resolver>> resolvers_;
    std::vector<coro::TimePoint> unhealthy_until_;
    domain::ResolverStrategy strategy_{domain::ResolverStrategy::CONCURRENT};
    Policy policy_;
};

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_RESOLVER_DISPATCHER_H
