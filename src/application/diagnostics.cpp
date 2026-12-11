#include "diagnostics.h"

#include <chrono>
#include <coroutine>  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include <expected>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/network_interfaces.h"
#include "application/ports/resolver.h"
#include "coro/scope.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error.h"
#include "support/fmt.hpp"
#include "yaddnsc/util/format.hpp"  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not

namespace app {

std::vector<DriverListItem> list_drivers(const DriverCatalogPort& catalog) {
    std::vector<DriverListItem> items;
    for (const auto& name : catalog.loaded_drivers()) {
        items.push_back(DriverListItem{.name = name, .detail = catalog.describe(name)});
    }
    return items;
}

std::vector<InterfaceListItem> list_interfaces(const NetworkInterfacesPort& interfaces) {
    std::vector<InterfaceListItem> items;
    // One enumeration pass: every row comes from the same live snapshot, so a
    // disappearing interface degrades to a missing row instead of an empty one.
    for (auto& row : interfaces.list()) {
        items.push_back(InterfaceListItem{.name = std::move(row.name), .addresses = std::move(row.addresses)});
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

coro::Task<DnsResolveOutcome> dns_resolve_command(ResolverPort& resolver, std::string host,
                                                  const domain::RecordKind type, coro::Duration budget) {
    auto bounded =
        co_await coro::with_timeout(budget, [&resolver, &host, type] { return dns_resolve(resolver, host, type); });
    if (bounded.timed_out) {
        co_return DnsResolveOutcome{
            .host = std::move(host),
            .type = type,
            .lookup = std::unexpected(
                domain::DnsErrorInfo{domain::DnsError::CONNECTION,
                                     fmt::format("DNS lookup timed out after {}s",
                                                 std::chrono::duration_cast<std::chrono::seconds>(budget).count())}),
        };
    }
    co_return std::move(*bounded);
}

}  // namespace app
