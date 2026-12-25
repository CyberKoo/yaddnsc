#include "diagnostics.h"

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "application/ports/network_interfaces.h"
#include "application/ports/resolver.h"
#include "domain/dns/record_kind.h"

namespace app {

std::vector<DriverListItem> list_drivers(const DriverCatalogPort& catalog) {
    std::vector<DriverListItem> items;
    for (const auto& name : catalog.loaded_drivers()) {
        items.push_back(DriverListItem{.name = name, .detail = catalog.describe(name)});
    }
    return items;
}

std::expected<DriverDescription, domain::DriverError> describe_driver(const DriverCatalogPort& catalog,
                                                                      const std::string_view name) {
    return catalog.describe(name);
}

std::vector<InterfaceListItem> list_interfaces(const NetworkInterfacesPort& interfaces) {
    // One enumeration pass: every row comes from the same live snapshot, so a
    // disappearing interface degrades to a missing row instead of an empty one.
    return interfaces.list();
}

std::optional<std::vector<domain::InetAddress>> interface_addresses(const NetworkInterfacesPort& interfaces,
                                                                    const std::string& name) {
    return interfaces.addresses(name);
}

coro::Task<DnsResolveOutcome> dns_resolve(ResolverPort& resolver, std::string host, const domain::RecordKind type) {
    DnsResolveOutcome outcome{
        .host = std::move(host),
        .type = type,
        .lookup = std::vector<std::string>{},
    };
    outcome.lookup = co_await resolver.resolve(outcome.host, type);
    co_return outcome;
}

}  // namespace app
