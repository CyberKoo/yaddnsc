#include "factory.h"

#include <algorithm>
#include <cctype>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include "domain/config/dns_config.h"
#include "domain/config/runtime_config.h"
#include "infrastructure/dns/bootstrap/bootstrap.h"
#include "infrastructure/dns/endpoint/endpoint.h"
#include "infrastructure/dns/resolver/classic.h"
#include "infrastructure/dns/resolver/doh.h"
#include "infrastructure/dns/resolver/doq.h"
#include "infrastructure/dns/resolver/dot.h"
#include "infrastructure/dns/resolver/resolver.h"
#include "infrastructure/http/types.h"
#include "infrastructure/logging/level_enabled.h"

#include "config_cmake.h"

namespace dns {
namespace {

using BackendResult = std::expected<std::unique_ptr<Resolver>, std::string>;

struct BackendBuilder {
    const DispatcherDependencies& deps;
    Policy policy;

    [[nodiscard]] BackendResult operator()(const ClassicEndpoint& ep) const {
        return std::make_unique<ClassicResolver>(ep, policy);
    }

    [[nodiscard]] BackendResult operator()(const DotEndpoint& ep) const {
        DotOptions options;
        options.policy = policy;
        options.resolve = deps.resolve;
        options.tls_context = deps.tls_context;
        return std::make_unique<DotResolver>(ep, std::move(options));
    }

    [[nodiscard]] BackendResult operator()(const DohEndpoint& ep) const {
        http::Options options;
        options.user_agent = deps.user_agent;
        options.resolve = deps.resolve;
        options.tls_context = deps.tls_context;
        options.h2_runtime = deps.h2_runtime;
        return std::make_unique<DohResolver>(ep, std::move(options), policy);
    }

    [[nodiscard]] BackendResult operator()([[maybe_unused]] const DoqEndpoint& ep) const {
#if YADDNSC_HAS_QUIC
        DoqOptions options;
        options.policy = policy;
        options.resolve = deps.resolve;
        options.quic_context = deps.quic_context;
        return std::make_unique<DoqResolver>(ep, std::move(options));
#else
        return std::unexpected("DoQ resolver is not supported by this build (requires OpenSSL >= 3.2 with QUIC)");
#endif
    }
};

[[nodiscard]] std::string format_strategy_name(const domain::ResolverStrategy strategy) {
    const std::string_view raw = magic_enum::enum_name(strategy);
    std::string lower;
    lower.reserve(raw.size());
    for (const char ch : raw) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return lower;
}

}  // namespace

std::expected<std::unique_ptr<Dispatcher>, std::string> make_dispatcher(
    const std::span<const ResolverEndpoint> endpoints, const domain::ResolverStrategy strategy,
    const DispatcherDependencies& deps, const Policy policy) {
    if (endpoints.empty()) {
        return std::unexpected("ResolverSettings.servers must not be empty");
    }

    const BackendBuilder builder{.deps = deps, .policy = policy};
    std::vector<std::unique_ptr<Resolver>> backends;
    backends.reserve(endpoints.size());
    for (const auto& endpoint : endpoints) {
        auto backend = std::visit(builder, endpoint);
        if (!backend) {
            return std::unexpected(std::move(backend.error()));
        }
        backends.push_back(std::move(*backend));
    }

    auto dispatcher = std::make_unique<Dispatcher>(std::move(backends), strategy, policy);
    if (logging::level_enabled(spdlog::level::debug)) {
        for (std::size_t i = 0; i < endpoints.size(); ++i) {
            SPDLOG_DEBUG("DNS resolver #{}: \"{}\" ({})", dispatcher->backend_id(i),
                         format_endpoint_for_log(endpoints[i]), endpoint_kind_label(endpoints[i]));
        }
    }
    if (endpoints.size() > 1) {
        SPDLOG_INFO("Configured {} custom resolver(s) in {} mode", endpoints.size(), format_strategy_name(strategy));
    }
    return dispatcher;
}

std::expected<std::unique_ptr<Dispatcher>, std::string> make_dispatcher(const domain::ResolverSettings& settings,
                                                                        const DispatcherDependencies& deps,
                                                                        Policy policy) {
    auto endpoints = parse_resolver_endpoints(settings.servers);
    if (!endpoints) {
        return std::unexpected(std::move(endpoints.error()));
    }
    if (deps.resolve) {
        return make_dispatcher(*endpoints, settings.strategy, deps, policy);
    }
    DispatcherDependencies effective_deps = deps;
    if (std::ranges::any_of(*endpoints,
                            [](const ResolverEndpoint& ep) { return !std::holds_alternative<ClassicEndpoint>(ep); })) {
        effective_deps.resolve = make_bootstrap_resolver(settings.bootstrap_servers, policy);
    }
    return make_dispatcher(*endpoints, settings.strategy, effective_deps, policy);
}

std::expected<std::unique_ptr<Dispatcher>, std::string> make_dispatcher(
    const domain::ResolverSettings& settings, std::shared_ptr<const net::TlsContext> tls_context, Policy policy) {
    return make_dispatcher(settings, DispatcherDependencies{.tls_context = std::move(tls_context)}, policy);
}

}  // namespace dns
