#ifndef YADDNSC_COMPOSITION_DIAGNOSTICS_DNS_H
#define YADDNSC_COMPOSITION_DIAGNOSTICS_DNS_H

namespace app {
struct DnsResolveRequest;
struct DnsResolverRequest;
}  // namespace app

namespace Composition::detail {
[[nodiscard]] int run_dns_resolve(const app::DnsResolveRequest& request);
[[nodiscard]] int run_dns_resolver(const app::DnsResolverRequest& request);
}  // namespace Composition::detail

#endif  // YADDNSC_COMPOSITION_DIAGNOSTICS_DNS_H
