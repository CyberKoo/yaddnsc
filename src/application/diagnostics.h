#ifndef YADDNSC_APPLICATION_DIAGNOSTICS_H
#define YADDNSC_APPLICATION_DIAGNOSTICS_H

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "application/ports/driver_catalog.h"
#include "application/ports/network_interfaces.h"
#include "coro/task.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error_info.h"
#include "domain/error/error.h"

/// Diagnostic command handlers — thin application functions over the ports.
///
/// Each function returns a result object; nothing here prints. The CLI
/// presenter maps result objects to text and exit codes. These are free
/// functions on purpose: per-command service classes would be empty shells.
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

/// Describe one loaded driver by name through the catalog port.
[[nodiscard]] std::expected<DriverDescription, domain::DriverError> describe_driver(const DriverCatalogPort& catalog,
                                                                                    std::string_view name);

/// One row of `interface list`: an interface name and its addresses.
using InterfaceListItem = InterfaceInfo;

/// List every interface with its addresses. Rows come from a single
/// enumeration pass (NetworkInterfacesPort::list()), so an interface that
/// disappears mid-listing simply has no row.
[[nodiscard]] std::vector<InterfaceListItem> list_interfaces(const NetworkInterfacesPort& interfaces);

/// Query the addresses of a single named network interface.
[[nodiscard]] std::optional<std::vector<domain::InetAddress>> interface_addresses(
    const NetworkInterfacesPort& interfaces, const std::string& name);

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
