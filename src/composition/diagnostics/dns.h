#ifndef YADDNSC_COMPOSITION_DIAGNOSTICS_DNS_H
#define YADDNSC_COMPOSITION_DIAGNOSTICS_DNS_H

namespace app {
struct DnsResolveRequest;
struct DnsResolverRequest;
}  // namespace app

namespace composition::detail {
class ProcessLogging;
}  // namespace composition::detail

namespace composition::detail {
[[nodiscard]] int run_dns_resolve(const app::DnsResolveRequest& request, const detail::ProcessLogging& logging);
[[nodiscard]] int run_dns_resolver(const app::DnsResolverRequest& request);
}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_DIAGNOSTICS_DNS_H
