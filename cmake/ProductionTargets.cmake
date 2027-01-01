# ==============================================================================
# Production module targets — static libraries with an explicit dependency
# direction:
#
#   domain ← application ← infrastructure/adapters ← composition/shared
#   composition/shared ← composition/{daemon, diagnostics} ← executable
#   The CLI adapter handles only input parsing and output presentation.
#
# Inter-module links are PUBLIC so tests can link a single module and get
# its transitive closure; third-party dependencies are PRIVATE to the
# modules that actually use them. No static-initialization registration
# exists anywhere in the tree, so plain static archives link correctly.
#
# The coroutine network module is grouped by responsibility under address/,
# transport/, tls/, quic/ and factory/; HTTP and the shared URI codec have
# their own targets.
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
    src/coro/host.cpp
    src/coro/loop.cpp
    src/coro/stop_signals.cpp
    src/coro/detail/execution_scheduler.cpp
    src/coro/detail/inbox.cpp
    src/coro/detail/loop_tracer.cpp
    src/coro/detail/nursery_state.cpp
    src/coro/detail/offload_dispatcher.cpp
    src/coro/detail/pipe.cpp
    src/coro/detail/poll_reactor.cpp
    src/coro/detail/timer_heap.cpp
)
yaddnsc_production_module(yaddnsc_coro)
target_link_libraries(yaddnsc_coro PRIVATE BS_thread_pool yaddnsc_fmt)

# Cryptographic randomness adapter (src/infrastructure/crypto/random.hpp).
# Isolated under infrastructure/ so support/ holds zero third-party crypto deps.
add_library(yaddnsc_crypto INTERFACE)
target_link_libraries(yaddnsc_crypto INTERFACE OpenSSL::Crypto)

# Pure RFC IPv4/IPv6 literal parser and canonical formatter (zero POSIX/domain deps).
add_library(yaddnsc_support_ip STATIC
    src/support/ip_literal.cpp
)
yaddnsc_production_module(yaddnsc_support_ip)

# POSIX dynamic shared-library RAII wrapper (dlopen/dlsym/dlclose).
add_library(yaddnsc_support_dl STATIC
    src/support/platform/shared_library.cpp
)
yaddnsc_production_module(yaddnsc_support_dl)
target_link_libraries(yaddnsc_support_dl PRIVATE ${CMAKE_DL_LIBS})

# RFC 3986 URI parser and reference resolver (pure value type, no I/O or domain deps).
add_library(yaddnsc_uri STATIC
    src/support/uri/uri.cpp
)
yaddnsc_production_module(yaddnsc_uri)
target_link_libraries(yaddnsc_uri PRIVATE yaddnsc_support_ip)

# Pure DNS endpoint grammar and policy shared by config checks and resolvers.
add_library(yaddnsc_dns_endpoint STATIC src/infrastructure/dns/endpoint/endpoint.cpp)
yaddnsc_production_module(yaddnsc_dns_endpoint)
target_link_libraries(yaddnsc_dns_endpoint PUBLIC yaddnsc_uri yaddnsc_domain PRIVATE yaddnsc_fmt)

# Coroutine transport layer — TCP, TLS, UDP, the sockaddr codec (SocketAddr),
# the pre-built TLS trust context and CA discovery. Targets are already-resolved
# InetAddress values; resolving a hostname is the resolver's business, not the
# transport's. OpenSSL stays PRIVATE: public headers expose opaque handles only.
add_library(yaddnsc_net STATIC
    src/infrastructure/network/transport/socket_ops.cpp
    src/infrastructure/network/transport/multicast.cpp
    src/infrastructure/network/address/socket_addr.cpp
    src/infrastructure/network/transport/tcp_stream.cpp
    src/infrastructure/network/tls/ssl_handle.cpp
    src/infrastructure/network/tls/detail/ssl_util.cpp
    src/infrastructure/network/tls/stream.cpp
    src/infrastructure/network/tls/context.cpp
    src/infrastructure/network/tls/trust_store.cpp
    src/infrastructure/network/tls/session_config.cpp
    src/infrastructure/network/transport/udp_socket.cpp
    src/infrastructure/network/transport/quic_stream.cpp
    src/infrastructure/network/transport/quic_connection.cpp
    src/infrastructure/network/tls/cert_util.cpp
    src/infrastructure/network/factory/default_stream_factory.cpp
)
if (YADDNSC_HAS_QUIC)
    target_sources(yaddnsc_net PRIVATE
        src/infrastructure/network/quic/context.cpp
        src/infrastructure/network/quic/error_classifier.cpp
        src/infrastructure/network/quic/io_pump.cpp
        src/infrastructure/network/quic/detail/ssl_error_log.cpp
        src/infrastructure/network/quic/detail/ssl_setup.cpp
        src/infrastructure/network/quic/detail/stream_registry.cpp
        src/infrastructure/network/quic/detail/stream_state.cpp
        src/infrastructure/network/quic/connection.cpp
        src/infrastructure/network/quic/stream.cpp
        src/infrastructure/network/factory/default_quic_factory.cpp
    )
endif ()
# Header-only log-level query helper shared by infrastructure modules that
# guard lazy formatting without pulling in yaddnsc_application.
add_library(yaddnsc_logging_level INTERFACE)
target_link_libraries(yaddnsc_logging_level INTERFACE yaddnsc_internal_headers spdlog::spdlog)

yaddnsc_production_module(yaddnsc_net)
target_link_libraries(yaddnsc_net
    PUBLIC yaddnsc_coro yaddnsc_domain
    PRIVATE OpenSSL::SSL OpenSSL::Crypto spdlog::spdlog yaddnsc_logging_level yaddnsc_fmt
)

# Low-level DNS wire exchanges (classic UDP/TCP, framed stream exchange,
# endpoint dial helpers) shared by bootstrap/ and resolver/.
add_library(yaddnsc_dns_transport STATIC
    src/infrastructure/dns/transport/exchange.cpp
)
yaddnsc_production_module(yaddnsc_dns_transport)
target_link_libraries(yaddnsc_dns_transport
    PUBLIC yaddnsc_net yaddnsc_domain yaddnsc_dns_endpoint
    PRIVATE yaddnsc_dns_codec spdlog::spdlog yaddnsc_logging_level yaddnsc_fmt
)

# Bootstrap hostname lookup and /etc/resolv.conf discovery.
# Assembly binds this policy to the HTTP hostname resolver; HTTP itself has no
# concrete DNS dependency.
add_library(yaddnsc_dns_bootstrap STATIC
    src/infrastructure/dns/bootstrap/bootstrap.cpp
    src/infrastructure/dns/bootstrap/resolv_conf.cpp
)
yaddnsc_production_module(yaddnsc_dns_bootstrap)
target_link_libraries(yaddnsc_dns_bootstrap
    PUBLIC yaddnsc_net yaddnsc_domain yaddnsc_dns_endpoint
    PRIVATE yaddnsc_dns_transport yaddnsc_dns_codec yaddnsc_crypto spdlog::spdlog yaddnsc_logging_level magic_enum yaddnsc_fmt
)

# Coroutine HTTP client and protocol implementation.
add_library(yaddnsc_http STATIC
    src/infrastructure/http/error.cpp
    src/infrastructure/http/response.cpp
    src/infrastructure/http/protocol/wire.cpp
    src/infrastructure/http/protocol/response_headers.cpp
    src/infrastructure/http/protocol/chunked.cpp
    src/infrastructure/http/protocol/exchange.cpp
    src/infrastructure/http/detail/wire_request.cpp
    src/infrastructure/http/detail/redirect.cpp
    src/infrastructure/http/detail/hop_exchange.cpp
    src/infrastructure/http/detail/redirect_exchange.cpp
    src/infrastructure/http/detail/transport.cpp
    src/infrastructure/http/detail/retry_policy.cpp
    src/infrastructure/http/detail/session_policy.cpp
    src/infrastructure/http/detail/h1_connection.cpp
    src/infrastructure/http/detail/pool_entry_index.cpp
    src/infrastructure/http/detail/protocol_negotiation.cpp
    src/infrastructure/http/h2_runtime.cpp
    src/infrastructure/http/h2/headers.cpp
    src/infrastructure/http/h2/stream_table.cpp
    src/infrastructure/http/h2/session.cpp
    src/infrastructure/http/h2/io_pump.cpp
    src/infrastructure/http/h2/connection.cpp
    src/infrastructure/http/connection_pool.cpp
    src/infrastructure/http/exchange.cpp
)
yaddnsc_production_module(yaddnsc_http)
target_link_libraries(yaddnsc_http
    PUBLIC yaddnsc_net yaddnsc_domain
    PRIVATE yaddnsc_uri yaddnsc_nghttp2_headers yaddnsc_support_dl picohttpparser spdlog::spdlog yaddnsc_fmt
)

# Full DNS resolvers (classic, DoT, DoH on yaddnsc_http, DoQ on OpenSSL >= 3.2),
# dispatcher, factory and resolver port adapter.
add_library(yaddnsc_dns STATIC
    src/infrastructure/dns/resolver/classic.cpp
    src/infrastructure/dns/resolver/dot.cpp
    src/infrastructure/dns/resolver/doh.cpp
    src/infrastructure/dns/resolver/dispatcher.cpp
    src/infrastructure/dns/resolver/factory.cpp
)
if (YADDNSC_HAS_QUIC)
    target_sources(yaddnsc_dns PRIVATE src/infrastructure/dns/resolver/doq.cpp)
endif ()
yaddnsc_production_module(yaddnsc_dns)
target_link_libraries(yaddnsc_dns
    PUBLIC yaddnsc_domain yaddnsc_dns_endpoint yaddnsc_net yaddnsc_coro yaddnsc_application
    PRIVATE yaddnsc_http yaddnsc_dns_transport yaddnsc_dns_bootstrap yaddnsc_uri yaddnsc_dns_codec yaddnsc_crypto spdlog::spdlog yaddnsc_logging_level magic_enum yaddnsc_fmt
)

# Domain layer — pure rules and value types (no I/O, threading, or clock reads).
# std::chrono time/duration value types are permitted.
# Also owns dns/error.cpp: DnsError is the port-level shared error vocabulary.
add_library(yaddnsc_domain STATIC
    src/domain/update/update_decision.cpp
    src/domain/update/update_schedule.cpp
    src/domain/network/inet_address.cpp
    src/domain/network/address_policy.cpp
    src/domain/error/dns_error.cpp
    src/domain/dns/record_kind.cpp
    src/domain/dns/fqdn.cpp
    src/domain/driver/capabilities.cpp
)
yaddnsc_production_module(yaddnsc_domain)
target_link_libraries(yaddnsc_domain PRIVATE yaddnsc_support_ip)
# Domain has no third-party or infrastructure dependency.

# Pure DNS wire codec — wire builder, framing, response parser and validator.
# The coroutine exchanges, bootstrap lookup and resolv.conf reader live in
# yaddnsc_dns_bootstrap.
add_library(yaddnsc_dns_codec STATIC
    src/infrastructure/dns/codec/wire_name.cpp
    src/infrastructure/dns/codec/rdata_format.cpp
    src/infrastructure/dns/codec/validator.cpp
    src/infrastructure/dns/codec/parser.cpp
    src/infrastructure/dns/codec/builder.cpp
)
yaddnsc_production_module(yaddnsc_dns_codec)
target_link_libraries(yaddnsc_dns_codec
    PUBLIC yaddnsc_domain
    PRIVATE yaddnsc_crypto spdlog::spdlog magic_enum yaddnsc_fmt
)

# Application layer — use cases, ports, and coroutine scheduling tasks
# (src/application/ and src/application/tasks/). Deliberately free of CLI11,
# OpenSSL, Glaze, spdlog and dlopen: logging goes through ports/log.h and
# external capabilities go through injected ports.
add_library(yaddnsc_application STATIC
    src/application/config_validation.cpp
    src/application/diagnostics.cpp
    src/application/environment_validator.cpp
    src/application/tasks/update_task.cpp
    src/application/tasks/subdomain_task.cpp
    src/application/tasks/main_loop.cpp
)
yaddnsc_production_module(yaddnsc_application)
target_link_libraries(yaddnsc_application
    PUBLIC yaddnsc_domain yaddnsc_fmt yaddnsc_coro
)

# Configuration infrastructure — JSON parsing, normalization, validation.
add_library(yaddnsc_config_infrastructure STATIC
    src/infrastructure/config/detail/bootstrap_dns.cpp
    src/infrastructure/config/detail/config.cpp
    src/infrastructure/config/loader.cpp
    src/infrastructure/config/detail/normalizer.cpp
    src/infrastructure/config/detail/redaction.cpp
    src/infrastructure/config/diagnostics/parse_diagnostic.cpp
    src/infrastructure/config/diagnostics/error_adapter.cpp
    src/infrastructure/config/diagnostics/json_lexer.cpp
    src/infrastructure/config/diagnostics/locator.cpp
    src/infrastructure/config/diagnostics/schema.cpp
    src/infrastructure/config/diagnostics/decision.cpp
    src/infrastructure/config/diagnostics/suggestion.cpp
    src/infrastructure/config/diagnostics/renderer.cpp
    src/infrastructure/config/detail/static_validator.cpp
)
yaddnsc_production_module(yaddnsc_config_infrastructure)
# Runtime/composition consumers enter through the Glaze-free config/loader.h
# façade; glaze::glaze and yaddnsc_uri stay PRIVATE to the config module.
target_link_libraries(yaddnsc_config_infrastructure
    PUBLIC yaddnsc_domain
    PRIVATE yaddnsc_dns_endpoint yaddnsc_uri glaze::glaze yaddnsc_fmt
)

# System IP-source helpers — live OS interface enumeration (pure domain + OS).
add_library(yaddnsc_ip_source_system STATIC
    src/infrastructure/ip_source/system/iface_util.cpp
    src/infrastructure/ip_source/system/ipv6_flags.cpp
)
yaddnsc_production_module(yaddnsc_ip_source_system)
target_link_libraries(yaddnsc_ip_source_system
    PUBLIC yaddnsc_domain
    PRIVATE spdlog::spdlog yaddnsc_fmt
)

# Plugin host — loading, immutable packages, catalog, ABI adapters and both
# session protocols. These objects form one subsystem: package vtables create
# sessions, so splitting them across static archives introduces a link cycle.
add_library(yaddnsc_plugin_infrastructure STATIC
    src/infrastructure/plugin/detail/plugin_loader.cpp
    src/infrastructure/plugin/detail/plugin_package.cpp
    src/infrastructure/plugin/detail/entry_error.cpp
    src/infrastructure/plugin/sync/package.cpp
    src/infrastructure/plugin/async/package.cpp
    src/infrastructure/plugin/sync/driver_instance.cpp
    src/infrastructure/plugin/driver_catalog.cpp
    src/infrastructure/plugin/driver_loader.cpp
    src/infrastructure/plugin/driver_gateway.cpp
    src/infrastructure/plugin/detail/abi_result.cpp
    src/infrastructure/plugin/detail/driver_http.cpp
    src/infrastructure/plugin/detail/host_services.cpp
    src/infrastructure/plugin/detail/cycle_runner.cpp
    src/infrastructure/plugin/sync/bridge.cpp
    src/infrastructure/plugin/sync/host_services.cpp
    src/infrastructure/plugin/sync/session.cpp
    src/infrastructure/plugin/async/event_packet.cpp
    src/infrastructure/plugin/async/services.cpp
    src/infrastructure/plugin/async/step.cpp
    src/infrastructure/plugin/async/http.cpp
    src/infrastructure/plugin/async/session.cpp
)
yaddnsc_production_module(yaddnsc_plugin_infrastructure)
target_link_libraries(yaddnsc_plugin_infrastructure
    PUBLIC yaddnsc_application yaddnsc_http
    PRIVATE yaddnsc_net yaddnsc_support_dl spdlog::spdlog yaddnsc_fmt
)

# Async IP sources — interface / HTTP / mDNS, plus the app::IpSourcePort and
# app::NetworkInterfacesPort adapters. Reuses OS interface enumeration from
# yaddnsc_ip_source_system.
add_library(yaddnsc_ip_source STATIC
    src/infrastructure/ip_source/detail/iface.cpp
    src/infrastructure/ip_source/detail/http.cpp
    src/infrastructure/ip_source/detail/mdns.cpp
    src/infrastructure/ip_source/detail/mdns_response.cpp
    src/infrastructure/ip_source/system_network_interfaces.cpp
    src/infrastructure/ip_source/adapter.cpp
)
yaddnsc_production_module(yaddnsc_ip_source)
target_link_libraries(yaddnsc_ip_source
    PUBLIC yaddnsc_domain yaddnsc_application yaddnsc_http yaddnsc_net yaddnsc_coro
    PRIVATE yaddnsc_ip_source_system yaddnsc_dns_codec spdlog::spdlog yaddnsc_logging_level yaddnsc_fmt
)

add_library(yaddnsc_logging_adapter STATIC
    src/infrastructure/logging/async_logging.cpp
    src/infrastructure/logging/level_scope.cpp
    src/infrastructure/logging/spdlog_logger.cpp
)
yaddnsc_production_module(yaddnsc_logging_adapter)
target_link_libraries(yaddnsc_logging_adapter
    PUBLIC yaddnsc_application yaddnsc_logging_level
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
add_library(yaddnsc_composition_shared STATIC
    src/composition/shared/config_error_format.cpp
    src/composition/shared/config_loading.cpp
    src/composition/shared/driver_assembly.cpp
    src/composition/shared/network_assembly.cpp
    src/composition/shared/process_logging.cpp
    src/composition/shared/runtime_assembly.cpp
    src/composition/shared/traced_loop.cpp
)
yaddnsc_production_module(yaddnsc_composition_shared)
target_link_libraries(yaddnsc_composition_shared
    PUBLIC
        yaddnsc_domain
        yaddnsc_application
        yaddnsc_dns
        yaddnsc_plugin_infrastructure
        yaddnsc_net
        yaddnsc_http
        yaddnsc_logging_adapter
    PRIVATE
        yaddnsc_config_infrastructure
        yaddnsc_dns_bootstrap
        spdlog::spdlog
)

# Long-running process composition — owns signals, the update loop and its lifecycle.
add_library(yaddnsc_composition_daemon STATIC
    src/composition/daemon/run.cpp
    src/composition/daemon/startup.cpp
)
yaddnsc_production_module(yaddnsc_composition_daemon)
target_link_libraries(yaddnsc_composition_daemon
    PUBLIC yaddnsc_application
    PRIVATE yaddnsc_composition_shared yaddnsc_ip_source spdlog::spdlog
)

# One-shot diagnostic composition — output goes through the CLI presenter,
# while daemon deliberately shares none of this command-line execution path.
add_library(yaddnsc_composition_diagnostics STATIC
    src/composition/diagnostics/runner.cpp
    src/composition/diagnostics/commands.cpp
    src/composition/diagnostics/dns.cpp
    src/composition/diagnostics/config.cpp
)
yaddnsc_production_module(yaddnsc_composition_diagnostics)
target_link_libraries(yaddnsc_composition_diagnostics
    PUBLIC yaddnsc_application
    PRIVATE
        yaddnsc_composition_shared
        yaddnsc_cli_adapter
        yaddnsc_config_infrastructure
        yaddnsc_ip_source
        yaddnsc_uri
)
