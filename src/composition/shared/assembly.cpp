#include "assembly.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "coro/host.h"
#include "coro/loop.h"
#include "domain/error/error.h"
#include "infrastructure/config/loader.h"
#include "infrastructure/dns/bootstrap/bootstrap.h"
#include "infrastructure/dns/bootstrap/resolv_conf.h"
#include "infrastructure/dns/resolver/factory.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/tls/context.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/plugin/driver_loader.h"
#include "infrastructure/plugin/plugin_package.h"

#include "config_cmake.h"
#include "version.h"

namespace {
/// Loop trace diagnostics ride the same compile-time gate as the rest of the
/// trace logging (YADDNSC_ENABLE_TRACE): when traces are compiled out the sink
/// stays null and every loop trace site costs one null check. When compiled
/// in, the runtime level filter (--log-level) applies inside spdlog as usual.
/// Reached only through make_traced_loop, which is the single place a command
/// obtains a loop.
void install_loop_trace_sink(coro::Loop& loop) {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
    loop.set_trace_sink(
        [](void*, std::string_view message, const std::source_location& where) noexcept {
            try {
                spdlog::default_logger_raw()->log(
                    spdlog::source_loc{where.file_name(), static_cast<int>(where.line()), where.function_name()},
                    spdlog::level::trace, "{}", message);
            } catch (...) {
                // A diagnostic callback must not propagate into the loop.
            }
        },
        nullptr);
#else
    static_cast<void>(loop);
#endif
}
}  // namespace

namespace Composition::internal {
/// Fill in the effective bootstrap DNS server list: the configured
/// bootstrap_dns wins; otherwise fall back to /etc/resolv.conf nameservers.
/// An empty result is not fatal — IP-literal targets still work — but every
/// hostname target (DoH/DoT server, HTTP IP source, provider API endpoint)
/// will fail fast at connect time, so say so once at startup.
void fill_bootstrap_servers(domain::ResolverSettings& resolver) {
    if (!resolver.bootstrap_servers.empty()) {
        return;
    }
    resolver.bootstrap_servers = dns::parse_resolv_conf();
    if (resolver.bootstrap_servers.empty()) {
        SPDLOG_WARN(
            "No bootstrap DNS servers available (no \"bootstrap_dns\" configured and no nameserver found in "
            "/etc/resolv.conf): hostname targets will fail to resolve. IP-literal targets are unaffected. "
            "(/etc/hosts and NSS are never consulted.)");
    }
}

/// Shared coroutine HTTP policy for the commands that build coroutine HTTP
/// clients (driver gateway, HTTP IP source). The coroutine client has its own
/// Options type; it carries the user agent and bootstrap DNS, plus the TLS and
/// connect policy defaults.
[[nodiscard]] http::Options make_coro_http_options(const domain::ResolverSettings& resolver,
                                                   std::shared_ptr<const net::TlsContext> tls_context) {
    http::Options opts;
    opts.user_agent = YADDNSC::get_full_version();
    opts.resolve = dns::make_bootstrap_resolver(resolver.bootstrap_servers, DNS_POLICY);
    opts.tls_context = std::move(tls_context);
    return opts;
}

/// Build the shared default trust context off the loop. CA discovery and load are
/// blocking file I/O, so this must run before `coro::run`. A machine without a
/// usable trust store still runs: the context comes back null and every TLS
/// connection then fails closed at connect, the same outcome the per-stream lazy
/// load produced.
[[nodiscard]] std::shared_ptr<const net::TlsContext> make_default_tls_context() {
    auto created = net::TlsContext::create(net::TlsTrustOptions{});
    if (!created) {
        SPDLOG_WARN("No usable TLS trust context could be built; TLS targets will fail to connect");
        return nullptr;
    }
    return std::move(*created);
}

/// Shared driver-gateway options for the daemon and config test's
/// validation loop.
[[nodiscard]] plugin::DriverGateway::Options make_gateway_options(const http::Options& http_options) {
    return {.http = http_options, .exchange_budget = std::chrono::seconds(5)};
}

[[nodiscard]] std::expected<std::unique_ptr<dns::Dispatcher>, domain::ConfigError> make_dispatcher(
    const domain::ResolverSettings& resolver, const http::Options& http_options) {
    dns::DispatcherDependencies deps;
    deps.tls_context = http_options.tls_context;
    deps.resolve = http_options.resolve;
    deps.user_agent = http_options.user_agent;
#if YADDNSC_HAS_DOQ
    if (http_options.tls_context != nullptr &&
        std::ranges::any_of(resolver.servers,
                            [](const domain::DnsServer& server) { return server.address.starts_with("quic://"); })) {
        if (auto quic_ctx = net::QuicContext::create_from(*http_options.tls_context)) {
            deps.quic_context = std::move(*quic_ctx);
        } else {
            SPDLOG_WARN("Failed to initialize QUIC trust context; DoQ targets will fail to connect");
        }
    }
#endif
    auto dispatcher = dns::make_dispatcher(resolver, deps, DNS_POLICY);
    if (!dispatcher) {
        return std::unexpected(
            domain::ConfigError{domain::ConfigError::Code::INVALID_RESOLVER, std::move(dispatcher.error())});
    }
    return std::move(*dispatcher);
}

[[nodiscard]] std::unique_ptr<coro::Loop> make_traced_loop() {
    auto loop = std::make_unique<coro::Loop>();
    install_loop_trace_sink(*loop);
    return loop;
}

[[nodiscard]] std::unique_ptr<plugin::DriverGateway> make_driver_gateway(const DriverCatalog& catalog,
                                                                         const logging::ExternalLogger& logger,
                                                                         coro::Loop& loop, coro::Nursery& cycle_nursery,
                                                                         const http::Options& http_options) {
    return std::make_unique<plugin::DriverGateway>(catalog, logger, coro::loop_poster(loop),
                                                   coro::nursery_token(cycle_nursery),
                                                   make_gateway_options(http_options));
}

// -----------------------------------------------------------------------
//  Shared assembly — the single entry points every command builds on.
// -----------------------------------------------------------------------

/// Extract the human-readable messages from collected validation errors.
[[nodiscard]] std::vector<std::string> collect_config_error_messages(std::span<const domain::ConfigError> errors) {
    std::vector<std::string> messages;
    messages.reserve(errors.size());
    for (const auto& error : errors) {
        messages.push_back(error.message);
    }
    return messages;
}

/// Join every collected validation error into one message so one command
/// reports all problems instead of only the first.
[[nodiscard]] std::string format_config_errors(std::span<const domain::ConfigError> errors) {
    std::string joined;
    for (const auto& error : errors) {
        if (!joined.empty()) {
            joined += '\n';
        }
        joined += error.message;
    }
    return joined;
}

/// Load exactly one validated runtime configuration for a composition path.
/// No runtime dependency may re-normalize the raw DTO afterwards.
[[nodiscard]] std::expected<domain::RuntimeConfig, std::vector<domain::ConfigError>> load_runtime_config(
    const std::string& config_path) {
    auto config = Config::load_and_validate_runtime_config(config_path);
    if (!config.has_value()) {
        return std::unexpected(std::move(config.error()));
    }
    fill_bootstrap_servers(config->resolver);
    return std::move(*config);
}

[[nodiscard]] std::expected<domain::ResolverSettings, std::vector<domain::ConfigError>> load_resolver_config(
    const std::string& config_path) {
    auto resolver = Config::load_and_validate_resolver_settings(config_path);
    if (!resolver.has_value()) {
        return std::unexpected(std::move(resolver.error()));
    }
    fill_bootstrap_servers(*resolver);
    return std::move(*resolver);
}

/// Fill a catalog with the configured drivers.
std::expected<DriverCatalog, CatalogLoadError> load_catalog(const domain::DriverSettings& settings) {
    auto loaded = DriverLoader::load(settings);
    if (!loaded) {
        const auto kind = loaded.error().code == plugin::DriverLoadError::Code::INVALID_SETTINGS
                              ? CatalogLoadError::Kind::CONFIG
                              : CatalogLoadError::Kind::PLUGIN;
        return std::unexpected(CatalogLoadError{kind, std::move(loaded.error().message)});
    }

    for (const auto& warning : loaded->warnings) {
        SPDLOG_WARN("{}", warning);
    }
    for (const auto& skipped : loaded->skipped) {
        SPDLOG_WARN("Skipping driver '{}': {}", plugin::driver_library_name(skipped.driver), skipped.message);
    }

    DriverCatalog catalog{std::move(loaded->packages)};
    const auto drivers = catalog.loaded_drivers();
    if (drivers.empty()) {
        SPDLOG_WARN("No drivers were loaded, DDNS updates will not be performed");
    } else {
        SPDLOG_INFO("Loaded {} driver(s)", drivers.size());
    }
    return catalog;
}

std::expected<DriverCatalog, CatalogLoadError> load_catalog(const domain::RuntimeConfig& config) {
    return load_catalog(config.drivers);
}

std::expected<DriverCatalog, CatalogLoadError> load_driver_catalog(const std::string& config_path) {
    auto settings = Config::load_driver_settings(config_path);
    if (!settings) {
        return std::unexpected(CatalogLoadError{CatalogLoadError::Kind::CONFIG, std::move(settings.error().message)});
    }
    return load_catalog(*settings);
}

}  // namespace Composition::internal
