# ==============================================================================
# Production module targets — static libraries with an explicit dependency
# direction:
#
#   domain ← application ← infrastructure/adapters ← composition
#   composition ← daemon / diagnostic composition ← executable
#   The CLI adapter handles only input parsing and output presentation.
#
# Inter-module links are PUBLIC so tests can link a single module and get
# its transitive closure; third-party dependencies are PRIVATE to the
# modules that actually use them. No static-initialization registration
# exists anywhere in the tree, so plain static archives link correctly.
#
# The coroutine network module is grouped by responsibility under address/,
# transport/ (including its detail/ helpers), tls/ and factory/; HTTP and the
# shared URI codec have their own targets.
# ==============================================================================

# Coroutine runtime core — the loop (poll fd table, timer heap, ready queue,
# cross-thread inbox), Task<T>, structured scopes, cancellation combinators,
# cancellable sleeps, AsyncMutex, offload and process stop handling. The offload
# pool is BS::thread_pool, reused rather than hand-rolled (see the pool note in
# src/coro/loop.h); it is named only inside Loop::Pool in
# loop.cpp, so BS_thread_pool is PRIVATE and never reaches a consumer of Task.
# Loop trace diagnostics leave through the injected Loop::TraceSink, formatted
# via the fmt facade (yaddnsc_fmt) — the module holds no logging backend;
# everything else is the standard library and POSIX.
add_library(yaddnsc_coro STATIC
    src/coro/cancel_scope.cpp
    src/coro/loop.cpp
    src/coro/stop_signals.cpp
    src/coro/detail/pipe.cpp
)
yaddnsc_production_module(yaddnsc_coro)
target_link_libraries(yaddnsc_coro PRIVATE BS_thread_pool yaddnsc_fmt)

# Coroutine transport layer — TCP, TLS, UDP, the sockaddr codec (SocketAddr),
# the pre-built TLS trust context and CA discovery. Targets are already-resolved
# InetAddress values; resolving a hostname is the resolver's business, not the
# transport's. OpenSSL is PUBLIC because tls_context.h publishes the SSL_CTX
# handle type.
add_library(yaddnsc_uri STATIC
    src/infrastructure/uri/uri.cpp
)
yaddnsc_production_module(yaddnsc_uri)
target_link_libraries(yaddnsc_uri PUBLIC yaddnsc_domain)

# Pure DNS endpoint grammar shared by config checks and resolver construction.
add_library(yaddnsc_dns_endpoint STATIC src/infrastructure/dns/endpoint.cpp)
yaddnsc_production_module(yaddnsc_dns_endpoint)
target_link_libraries(yaddnsc_dns_endpoint PUBLIC yaddnsc_uri yaddnsc_domain PRIVATE yaddnsc_fmt)

add_library(yaddnsc_net STATIC
    src/infrastructure/network/transport/socket_ops.cpp
    src/infrastructure/network/transport/multicast.cpp
    src/infrastructure/network/address/socket_addr.cpp
    src/infrastructure/network/transport/tcp_stream.cpp
    src/infrastructure/network/tls/stream.cpp
    src/infrastructure/network/tls/context.cpp
    src/infrastructure/network/tls/session_config.cpp
    src/infrastructure/network/transport/udp_socket.cpp
    src/infrastructure/network/tls/cert_util.cpp
    src/infrastructure/network/factory/default_stream_factory.cpp
)
if (YADDNSC_HAS_DOQ)
    target_sources(yaddnsc_net PRIVATE
        src/infrastructure/network/quic/context.cpp
        src/infrastructure/network/quic/connection.cpp
        src/infrastructure/network/factory/default_quic_factory.cpp
    )
endif ()
yaddnsc_production_module(yaddnsc_net)
target_link_libraries(yaddnsc_net
    PUBLIC yaddnsc_coro yaddnsc_domain OpenSSL::SSL OpenSSL::Crypto
    PRIVATE spdlog::spdlog yaddnsc_fmt
)

# Low-level DNS exchange and bootstrap lookup. Assembly binds this policy to
# the HTTP hostname resolver; HTTP itself has no concrete DNS dependency.
add_library(yaddnsc_dns_bootstrap STATIC
    src/infrastructure/dns/exchange.cpp
    src/infrastructure/dns/bootstrap/bootstrap.cpp
)
yaddnsc_production_module(yaddnsc_dns_bootstrap)
target_link_libraries(yaddnsc_dns_bootstrap
    PUBLIC yaddnsc_net yaddnsc_domain
    PRIVATE yaddnsc_dns_classic spdlog::spdlog magic_enum yaddnsc_fmt
)

# Coroutine HTTP client and protocol implementation.
add_library(yaddnsc_http STATIC
    src/infrastructure/http/error.cpp
    src/infrastructure/http/protocol/wire.cpp
    src/infrastructure/http/protocol/exchange.cpp
    src/infrastructure/http/wire_request.cpp
    src/infrastructure/http/redirect.cpp
    src/infrastructure/http/redirect_exchange.cpp
    src/infrastructure/http/transport.cpp
    src/infrastructure/http/session_policy.cpp
    src/infrastructure/http/session.cpp
    src/infrastructure/http/client.cpp
    src/infrastructure/http/persistent_client.cpp
)
yaddnsc_production_module(yaddnsc_http)
target_link_libraries(yaddnsc_http
    PUBLIC yaddnsc_net yaddnsc_uri yaddnsc_domain
    PRIVATE picohttpparser spdlog::spdlog yaddnsc_fmt
)

# Full coroutine DNS resolvers, including DoH (built on yaddnsc_http) and DoQ (OpenSSL >= 3.2).
add_library(yaddnsc_coro_dns STATIC
    src/infrastructure/dns/resolver/classic.cpp
    src/infrastructure/dns/resolver/dot.cpp
    src/infrastructure/dns/resolver/doh.cpp
    src/infrastructure/dns/dispatcher.cpp
    src/infrastructure/dns/factory.cpp
)
if (YADDNSC_HAS_DOQ)
    target_sources(yaddnsc_coro_dns PRIVATE src/infrastructure/dns/resolver/doq.cpp)
endif ()
yaddnsc_production_module(yaddnsc_coro_dns)
target_link_libraries(yaddnsc_coro_dns
    PUBLIC yaddnsc_http yaddnsc_dns_bootstrap yaddnsc_uri yaddnsc_domain
    PRIVATE yaddnsc_dns_classic yaddnsc_dns_endpoint spdlog::spdlog magic_enum yaddnsc_fmt
)

# Domain layer — pure rules and value types (no I/O, threading, or clock reads).
# std::chrono time/duration value types are permitted.
# Also owns dns/error.cpp: DnsError is the port-level shared error vocabulary.
add_library(yaddnsc_domain STATIC
    src/domain/update/update_decision.cpp
    src/domain/network/inet_address.cpp
    src/domain/error/dns_error.cpp
    src/domain/dns/record_kind.cpp
    src/domain/driver/capabilities.cpp
    src/domain/address_policy.cpp
    src/domain/fqdn.cpp
)
yaddnsc_production_module(yaddnsc_domain)
# Domain has no third-party or infrastructure dependency.

# Classic DNS wire logic — wire format, response parser/validator and the
# resolv.conf reader. The coroutine exchanges and bootstrap lookup are in
# yaddnsc_dns_bootstrap.
add_library(yaddnsc_dns_classic STATIC
    src/infrastructure/dns/validator.cpp
    src/infrastructure/dns/parser.cpp
    src/infrastructure/dns/wire/builder.cpp
    src/infrastructure/dns/bootstrap/resolv_conf.cpp
)
yaddnsc_production_module(yaddnsc_dns_classic)
target_link_libraries(yaddnsc_dns_classic
    PUBLIC yaddnsc_domain
    # OpenSSL::Crypto: the wire builder draws random query IDs via RAND_bytes.
    PRIVATE spdlog::spdlog magic_enum OpenSSL::Crypto yaddnsc_fmt
)

# Application layer — the retained use cases and ports. Deliberately free of
# CLI11, OpenSSL, Glaze, spdlog and dlopen: logging goes through the
# ports/log.h facade.
add_library(yaddnsc_application STATIC
    src/application/config_validation.cpp
    src/application/diagnostics.cpp
    src/application/environment_validator.cpp
)
yaddnsc_production_module(yaddnsc_application)
target_link_libraries(yaddnsc_application
    # PUBLIC yaddnsc_coro: application/diagnostics.h returns a coro::Task, so
    # every consumer needs the runtime's headers (and its BS_thread_pool path).
    PUBLIC yaddnsc_domain yaddnsc_fmt yaddnsc_coro
)

# Configuration infrastructure — JSON parsing, normalization, validation.
add_library(yaddnsc_config_infrastructure STATIC
    src/infrastructure/config/bootstrap_dns.cpp
    src/infrastructure/config/config.cpp
    src/infrastructure/config/ip_literal.cpp
    src/infrastructure/config/normalizer.cpp
    src/infrastructure/config/redaction.cpp
    src/infrastructure/config/diagnostics/parse_diagnostic.cpp
    src/infrastructure/config/diagnostics/error_adapter.cpp
    src/infrastructure/config/diagnostics/locator.cpp
    src/infrastructure/config/diagnostics/schema.cpp
    src/infrastructure/config/diagnostics/decision.cpp
    src/infrastructure/config/diagnostics/suggestion.cpp
    src/infrastructure/config/diagnostics/renderer.cpp
    src/infrastructure/config/static_validator.cpp
)
yaddnsc_production_module(yaddnsc_config_infrastructure)
# config/config.h exposes glaze types in its interface; the static validator
# uses the lightweight URI codec for resolver-address checks.
target_link_libraries(yaddnsc_config_infrastructure
    PUBLIC yaddnsc_domain yaddnsc_uri glaze::glaze yaddnsc_fmt
    PRIVATE yaddnsc_dns_endpoint spdlog::spdlog
)

# IP-source infrastructure — live interface enumeration, the mDNS response
# filter and the NetworkInterfaces port implementation.
add_library(yaddnsc_ip_source_infrastructure STATIC
    src/infrastructure/ip_source/iface_util.cpp
    src/infrastructure/ip_source/ipv6_flags.cpp
    src/infrastructure/ip_source/mdns_response.cpp
    src/infrastructure/ip_source/system_network_interfaces.cpp
)
yaddnsc_production_module(yaddnsc_ip_source_infrastructure)
target_link_libraries(yaddnsc_ip_source_infrastructure
    PUBLIC yaddnsc_domain
    PRIVATE yaddnsc_dns_classic spdlog::spdlog yaddnsc_fmt
)

# Plugin host — loading, immutable packages, catalog, ABI adapters and both
# session protocols. These objects form one subsystem: package vtables create
# sessions, so splitting them across static archives introduces a link cycle.
add_library(yaddnsc_plugin_infrastructure STATIC
    src/infrastructure/plugin/shared_library.cpp
    src/infrastructure/plugin/plugin_loader.cpp
    src/infrastructure/plugin/plugin_package.cpp
    src/infrastructure/plugin/detail/entry_error.cpp
    src/infrastructure/plugin/sync/package.cpp
    src/infrastructure/plugin/async/package.cpp
    src/infrastructure/plugin/sync/driver_instance.cpp
    src/infrastructure/plugin/driver_catalog.cpp
    src/infrastructure/plugin/driver_loader.cpp
    src/infrastructure/plugin/driver_gateway.cpp
    src/infrastructure/plugin/detail/abi_result.cpp
    src/infrastructure/plugin/detail/host_services.cpp
    src/infrastructure/plugin/detail/cycle_runner.cpp
    src/infrastructure/plugin/sync/bridge.cpp
    src/infrastructure/plugin/sync/host_services.cpp
    src/infrastructure/plugin/sync/session.cpp
    src/infrastructure/plugin/async/services.cpp
    src/infrastructure/plugin/async/step.cpp
    src/infrastructure/plugin/async/http.cpp
    src/infrastructure/plugin/async/session.cpp
)
yaddnsc_production_module(yaddnsc_plugin_infrastructure)
target_link_libraries(yaddnsc_plugin_infrastructure
    PUBLIC yaddnsc_application
    PRIVATE yaddnsc_http yaddnsc_net spdlog::spdlog yaddnsc_fmt ${CMAKE_DL_LIBS}
)

# Coroutine application layer — the per-subdomain scheduling coroutines, the run
# root and the coroutine diagnostic handlers (src/application/tasks/). Built on
# the coroutine runtime and the domain layer only; it names application ports,
# never a concrete infrastructure type.
add_library(yaddnsc_coro_application STATIC
    src/application/tasks/update_task.cpp
    src/application/tasks/subdomain_task.cpp
    src/application/tasks/main_loop.cpp
)
yaddnsc_production_module(yaddnsc_coro_application)
target_link_libraries(yaddnsc_coro_application
    PUBLIC yaddnsc_domain yaddnsc_coro
    PRIVATE yaddnsc_application yaddnsc_fmt
)

# Coroutine IP sources — interface / HTTP / mDNS, plus the app::IpSourcePort
# adapter. It reuses the interface-enumeration and mDNS response filter from
# yaddnsc_ip_source_infrastructure.
add_library(yaddnsc_coro_ip_source STATIC
    src/infrastructure/ip_source/iface.cpp
    src/infrastructure/ip_source/http.cpp
    src/infrastructure/ip_source/mdns.cpp
    src/infrastructure/ip_source/adapter.cpp
)
yaddnsc_production_module(yaddnsc_coro_ip_source)
target_link_libraries(yaddnsc_coro_ip_source
    PUBLIC yaddnsc_domain yaddnsc_coro_dns yaddnsc_coro
    PRIVATE yaddnsc_ip_source_infrastructure spdlog::spdlog yaddnsc_fmt
)

add_library(yaddnsc_logging_adapter STATIC
    src/infrastructure/logging/async_logging.cpp
    src/infrastructure/logging/spdlog_logger.cpp
)
yaddnsc_production_module(yaddnsc_logging_adapter)
target_link_libraries(yaddnsc_logging_adapter
    PUBLIC yaddnsc_application
    PRIVATE spdlog::spdlog
)

# CLI adapter — argument parsing and output presentation.
add_library(yaddnsc_cli_adapter STATIC
    src/cli/parser.cpp
    src/cli/presenter.cpp
)
yaddnsc_production_module(yaddnsc_cli_adapter)
target_link_libraries(yaddnsc_cli_adapter
    PUBLIC yaddnsc_application
    PRIVATE CLI11::CLI11 magic_enum yaddnsc_fmt
)

# Shared composition recipes — no command-line or process-mode dependency.
add_library(yaddnsc_composition STATIC
    src/composition/shared/assembly.cpp
    src/composition/shared/process_logging.cpp
)
yaddnsc_production_module(yaddnsc_composition)
target_link_libraries(yaddnsc_composition
    PUBLIC
        yaddnsc_domain
        yaddnsc_application
        yaddnsc_config_infrastructure
        yaddnsc_dns_classic
        yaddnsc_coro_dns
        yaddnsc_ip_source_infrastructure
        yaddnsc_plugin_infrastructure
        yaddnsc_logging_adapter
        yaddnsc_net
        yaddnsc_uri
        spdlog::spdlog
    PRIVATE yaddnsc_fmt
)

# Long-running process mode — owns signals, the update loop and its lifecycle.
add_library(yaddnsc_daemon STATIC src/daemon/run.cpp)
yaddnsc_production_module(yaddnsc_daemon)
target_link_libraries(yaddnsc_daemon
    PUBLIC yaddnsc_composition yaddnsc_coro_application yaddnsc_coro_ip_source
    PRIVATE spdlog::spdlog yaddnsc_fmt
)

# One-shot diagnostic composition — output goes through the CLI presenter,
# while daemon deliberately shares none of this command-line execution path.
add_library(yaddnsc_diagnostic_composition STATIC
    src/composition/diagnostics/runner.cpp
    src/composition/diagnostics/commands.cpp
    src/composition/diagnostics/dns.cpp
    src/composition/diagnostics/config.cpp
)
yaddnsc_production_module(yaddnsc_diagnostic_composition)
target_link_libraries(yaddnsc_diagnostic_composition
    PUBLIC yaddnsc_composition yaddnsc_cli_adapter
    PRIVATE spdlog::spdlog magic_enum yaddnsc_fmt
)
