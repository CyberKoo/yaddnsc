#include "dns.h"

#include <chrono>
#include <coroutine>  // IWYU pragma: keep — IWYU attributes coroutine lowering here; clangd does not
#include <string>
#include <vector>

#include <magic_enum/magic_enum.hpp>

#include "application/diagnostics.h"
#include "application/requests.h"
#include "cli/presenter.h"
#include "composition/shared/assembly.h"
#include "coro/run.hpp"
#include "domain/config/dns_config.h"
#include "infrastructure/config/config.h"
#include "infrastructure/dns/resolver_adapter.h"
#include "infrastructure/uri/uri.h"

namespace coro {
class Loop;
}  // namespace coro

namespace Composition::detail {
namespace {

/// Presentation view of one configured DNS server. URI parsing belongs to
/// the composition root; the CLI only formats what it is handed. A
/// malformed address keeps its raw text, so an invalid configuration stays
/// inspectable.
[[nodiscard]] Cli::DnsServerView make_dns_server_view(const domain::DnsServer& server) {
    Cli::DnsServerView view{.original = server.address, .port = server.port};

    const auto uri = Uri::parse(server.address);
    if (!uri.has_value()) {
        return view;
    }

    view.endpoint = Cli::DnsServerEndpoint{.origin = uri->get_origin(),
                                           .host_literal = std::string{uri->get_host_literal()},
                                           .path = std::string{uri->get_path()},
                                           .has_scheme = !uri->get_schema().empty()};
    return view;
}

}  // namespace

int run_dns_resolve(const app::DnsResolveRequest& request) {
    const auto resolver = internal::load_resolver_config(request.config_path);
    const auto tls_context = internal::make_default_tls_context();
    const auto dispatcher = internal::make_dispatcher(resolver, tls_context);
    dns::DispatcherResolverPort resolver_port{*dispatcher};
    // A plain root preserves the default Ctrl-C disposition for this one-shot request.
    auto loop = internal::make_traced_loop();
    const auto outcome =
        coro::run(*loop, app::dns_resolve_command(resolver_port, request.host, request.type, std::chrono::seconds{30}));
    return Cli::present_dns_resolve(outcome);
}

int run_dns_resolver(const app::DnsResolverRequest& request) {
    // Intentionally show the raw DTO: inspection must work even when runtime validation fails.
    const auto resolver = Config::load_config(request.config_path).resolver;
    std::vector<Cli::DnsServerView> servers;
    servers.reserve(resolver.servers.size());
    for (const auto& server : resolver.servers) {
        servers.push_back(make_dns_server_view(server));
    }
    return Cli::present_dns_resolver(resolver.use_custom_servers, magic_enum::enum_name(resolver.strategy), servers);
}

}  // namespace Composition::detail
