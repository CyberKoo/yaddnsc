#ifndef YADDNSC_APPLICATION_DIAGNOSTICS_H
#define YADDNSC_APPLICATION_DIAGNOSTICS_H

#include <expected>
#include <string>
#include <vector>

#include "application/ports/driver_catalog.h"
#include "coro/task.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error_info.h"
#include "domain/error/error.h"

/// Diagnostic command use cases — application functions with orchestration
/// logic over ports (single-call read-only queries go straight from composition
/// to their port). Each function returns a result value; nothing here prints.
namespace app {

class ResolverPort;

/// One row of `driver list`: the loaded name plus either its descriptor
/// or the structured error from the failed descriptor query.
struct DriverListItem {
    std::string name;
    std::expected<DriverDescription, domain::DriverError> detail;
};

/// List every loaded driver with its description. Missing drivers are captured
/// into the item; allocation failures and other unexpected exceptions propagate.
[[nodiscard]] std::vector<DriverListItem> list_drivers(const DriverCatalogPort& catalog);

/// Outcome of one DNS lookup.
struct DnsResolveOutcome {
    std::string host;
    domain::RecordKind type;
    std::expected<std::vector<std::string>, domain::DnsErrorInfo> lookup;
};

/// Look up a typed record through the resolver port. The caller owns record-kind
/// parsing and any surrounding deadline scope (`coro::with_timeout`), so this
/// function carries no command-line conversion or I/O budget parameter.
[[nodiscard]] coro::Task<DnsResolveOutcome> dns_resolve(ResolverPort& resolver, std::string host,
                                                        domain::RecordKind type);

}  // namespace app

#endif  // YADDNSC_APPLICATION_DIAGNOSTICS_H
