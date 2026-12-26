#include "diagnostics.h"

#include <string>
#include <utility>
#include <vector>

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
