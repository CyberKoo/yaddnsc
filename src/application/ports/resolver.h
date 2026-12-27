#ifndef YADDNSC_APPLICATION_PORTS_RESOLVER_H
#define YADDNSC_APPLICATION_PORTS_RESOLVER_H

#include <expected>
#include <string>
#include <vector>

#include "coro/task.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error_info.h"

namespace app {

/// Look up current DNS records for updates and one-shot diagnostics.
///
/// Failure: DnsErrorInfo values; cancellation propagates as `coro::Cancelled`.
/// The await is a scope checkpoint. The port must outlive the task.
/// Thread safety: an implementation may hold session state; loop-thread only.
class ResolverPort {
public:
    virtual ~ResolverPort() = default;

    ResolverPort(const ResolverPort&) = delete;
    ResolverPort& operator=(const ResolverPort&) = delete;

    [[nodiscard]] virtual coro::Task<std::expected<std::vector<std::string>, domain::DnsErrorInfo>> resolve(
        std::string host, domain::RecordKind type) = 0;

protected:
    ResolverPort() = default;
    ResolverPort(ResolverPort&&) noexcept = default;
    ResolverPort& operator=(ResolverPort&&) noexcept = default;
};

}  // namespace app

#endif  // YADDNSC_APPLICATION_PORTS_RESOLVER_H
