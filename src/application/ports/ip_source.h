#ifndef YADDNSC_APPLICATION_PORTS_IP_SOURCE_H
#define YADDNSC_APPLICATION_PORTS_IP_SOURCE_H

#include <expected>
#include <string_view>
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
    std::string_view interface{};
    std::string_view param{};
};

/// Obtain local address candidates for a subdomain.
///
/// Failure: IpSourceError values; cancellation propagates as `coro::Cancelled`.
/// An empty candidate list is a success. The port and borrowed query backing
/// storage must outlive the task. Thread safety: loop-thread only.
class IpSourcePort {
public:
    virtual ~IpSourcePort() = default;

    [[nodiscard]] virtual coro::Task<std::expected<std::vector<domain::AddressCandidate>, domain::IpSourceError>>
    resolve(IpSourceQuery query) = 0;
};

}  // namespace app

#endif  // YADDNSC_APPLICATION_PORTS_IP_SOURCE_H
