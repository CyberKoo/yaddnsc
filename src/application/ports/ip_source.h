#ifndef YADDNSC_APPLICATION_PORTS_IP_SOURCE_H
#define YADDNSC_APPLICATION_PORTS_IP_SOURCE_H

#include <expected>
#include <string>
#include <vector>

#include "coro/task.hpp"
#include "domain/config/ip_source_kind.h"
#include "domain/dns/record_kind.h"
#include "domain/error/error.h"
#include "domain/network/address_policy.h"

namespace app {

/// Narrow IP-source query slice: carries only the source-selection fields
/// needed to obtain local address candidates (never driver credentials).
struct IpSourceQuery {
    domain::RecordKind record_kind{};
    domain::IpSource source_kind{domain::IpSource::INTERFACE};
    std::string interface{};
    std::string param{};
};

/// Obtain local address candidates for a subdomain.
///
/// Failure: IpSourceError values; cancellation propagates as `coro::Cancelled`.
/// An empty candidate list is a success. The port must outlive the task.
/// Thread safety: loop-thread only.
class IpSourcePort {
public:
    virtual ~IpSourcePort() = default;

    IpSourcePort(const IpSourcePort&) = delete;
    IpSourcePort& operator=(const IpSourcePort&) = delete;

    [[nodiscard]] virtual coro::Task<std::expected<std::vector<domain::AddressCandidate>, domain::IpSourceError>>
    resolve(IpSourceQuery query) = 0;

protected:
    IpSourcePort() = default;
    IpSourcePort(IpSourcePort&&) noexcept = default;
    IpSourcePort& operator=(IpSourcePort&&) noexcept = default;
};

}  // namespace app

#endif  // YADDNSC_APPLICATION_PORTS_IP_SOURCE_H
