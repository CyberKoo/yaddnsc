#include "dns.h"

#include <chrono>
#include <expected>
#include <string>
#include <utility>
#include <vector>

#include "application/diagnostics.h"
#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/shared/config_error_format.h"
#include "composition/shared/config_loading.h"
#include "composition/shared/network_assembly.h"
#include "composition/shared/policy.h"
#include "composition/shared/process_logging.h"
#include "composition/shared/traced_loop.h"
#include "coro/run.hpp"
#include "coro/scope.hpp"
#include "domain/config/dns_config.h"
#include "domain/error/dns_error.h"
#include "domain/error/dns_error_info.h"
#include "infrastructure/config/loader.h"
#include "infrastructure/dns/resolver/dispatcher.h"  // IWYU pragma: keep — complete type required for unique_ptr destruction and DnsResolverPort conversion
#include "support/fmt.hpp"
#include "support/uri/uri.h"

namespace composition::detail {
namespace {

/// Presentation view of one configured DNS server. URI parsing belongs to
/// the composition root; the CLI only formats what it is handed. A
/// malformed address keeps its raw text, so an invalid configuration stays
/// inspectable.
[[nodiscard]] cli::DnsServerView make_dns_server_view(domain::DnsServer server) {
    const auto uri = support::Uri::parse(server.address);
    cli::DnsServerView view{.original = std::move(server.address), .port = server.port};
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

int run_dns_resolve(const app::DnsResolveRequest& request, const detail::ProcessLogging& logging) {
    auto loaded_resolver = detail::load_resolver_config(request.config_path);
    if (!loaded_resolver.has_value()) {
        return cli::present_error(detail::format_config_errors(loaded_resolver.error()));
    }
    const auto resolver = std::move(*loaded_resolver);
    const auto network = detail::make_shared_network_resources(resolver, detail::make_default_tls_context());
    auto created_dispatcher = detail::make_dispatcher(resolver, network);
    if (!created_dispatcher.has_value()) {
        return cli::present_error(created_dispatcher.error().message);
    }
    const auto dispatcher = std::move(*created_dispatcher);
    // A plain root preserves the default Ctrl-C disposition for this one-shot request.
    detail::TracedLoop loop{logging};
    auto bounded = coro::run(loop.get(), coro::with_timeout(detail::DNS_DIAGNOSTIC_BUDGET,
                                                            app::dns_resolve(*dispatcher, request.host, request.type)));
    const app::DnsResolveOutcome outcome =
        bounded.timed_out
            ? app::DnsResolveOutcome{
                  .host = request.host,
                  .type = request.type,
                  .lookup = std::unexpected(domain::DnsErrorInfo{
                      domain::DnsError::CONNECTION,
                      fmt::format("DNS lookup timed out after {}s", detail::DNS_DIAGNOSTIC_BUDGET.count())}),
              }
            : std::move(*bounded);
    return cli::present_dns_resolve(outcome);
}

int run_dns_resolver(const app::DnsResolverRequest& request) {
    // Intentionally show the raw DTO: inspection must work even when runtime validation fails.
    auto resolver = config::load_file(request.config_path).transform([](const config::Document& document) {
        return config::extract_raw_resolver(document);
    });
    if (!resolver.has_value()) {
        return cli::present_error(resolver.error().message);
    }
    std::vector<cli::DnsServerView> servers;
    servers.reserve(resolver->servers.size());
    for (auto& server : resolver->servers) {
        servers.push_back(make_dns_server_view(std::move(server)));
    }
    return cli::present_dns_resolver(resolver->use_custom_servers, resolver->strategy, servers);
}

}  // namespace composition::detail
