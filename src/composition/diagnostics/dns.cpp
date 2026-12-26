#include "dns.h"

#include <chrono>
#include <expected>
#include <string>
#include <utility>
#include <vector>

#include "application/diagnostics.h"
#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/shared/assembly.h"
#include "coro/run.hpp"
#include "coro/scope.hpp"
#include "domain/config/dns_config.h"
#include "domain/error/dns_error.h"
#include "domain/error/dns_error_info.h"
#include "infrastructure/config/loader.h"
#include "infrastructure/dns/resolver/dispatcher.h"
#include "support/uri/uri.h"

namespace coro {
class Loop;
}  // namespace coro

namespace composition::detail {
namespace {

/// Presentation view of one configured DNS server. URI parsing belongs to
/// the composition root; the CLI only formats what it is handed. A
/// malformed address keeps its raw text, so an invalid configuration stays
/// inspectable.
[[nodiscard]] cli::DnsServerView make_dns_server_view(const domain::DnsServer& server) {
    cli::DnsServerView view{.original = server.address, .port = server.port};

    const auto uri = support::Uri::parse(server.address);
    if (!uri.has_value()) {
        return view;
    }

    view.endpoint = cli::DnsServerEndpoint{.origin = uri->get_origin(),
                                           .host_literal = std::string{uri->get_host_literal()},
                                           .path = std::string{uri->get_path()},
                                           .has_scheme = !uri->get_schema().empty()};
    return view;
}

}  // namespace

int run_dns_resolve(const app::DnsResolveRequest& request) {
    auto resolver = detail::load_resolver_config(request.config_path);
    if (!resolver.has_value()) {
        return cli::present_error(detail::format_config_errors(resolver.error()));
    }
    const auto tls_context = detail::make_default_tls_context();
    const auto http_options = detail::make_coro_http_options(*resolver, tls_context);
    auto dispatcher = detail::make_dispatcher(*resolver, http_options);
    if (!dispatcher.has_value()) {
        return cli::present_error(dispatcher.error().message);
    }
    // A plain root preserves the default Ctrl-C disposition for this one-shot request.
    auto loop = detail::make_traced_loop();
    auto bounded = coro::run(*loop, coro::with_timeout(detail::DNS_DIAGNOSTIC_BUDGET,
                                                       app::dns_resolve(**dispatcher, request.host, request.type)));
    const app::DnsResolveOutcome outcome =
        bounded.timed_out
            ? app::DnsResolveOutcome{
                  .host = request.host,
                  .type = request.type,
                  .lookup = std::unexpected(domain::DnsErrorInfo{
                      domain::DnsError::CONNECTION,
                      "DNS lookup timed out after " +
                          std::to_string(
                              std::chrono::duration_cast<std::chrono::seconds>(detail::DNS_DIAGNOSTIC_BUDGET)
                                  .count()) +
                          "s"}),
              }
            : std::move(*bounded);
    return cli::present_dns_resolve(outcome);
}

int run_dns_resolver(const app::DnsResolverRequest& request) {
    // Intentionally show the raw DTO: inspection must work even when runtime validation fails.
    auto resolver = config::load_raw_resolver_view(request.config_path);
    if (!resolver.has_value()) {
        return cli::present_error(resolver.error().message);
    }
    std::vector<cli::DnsServerView> servers;
    servers.reserve(resolver->servers.size());
    for (const auto& server : resolver->servers) {
        servers.push_back(make_dns_server_view(server));
    }
    return cli::present_dns_resolver(resolver->use_custom_servers, resolver->strategy, servers);
}

}  // namespace composition::detail
