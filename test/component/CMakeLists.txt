# ==============================================================================
# Component tests — real I/O in a controlled environment
#
# These tests exercise production code paths that depend on OS resources:
#   - Loopback sockets  (TCP/UDP)
#   - Network interface enumeration
#   - CA certificate path discovery
#   - Local HTTP server + multicast mDNS
#
# They do NOT require external network access or privileged operations.
#
# Note: test targets link the production module targets (directly or via
# yaddnsc_prod_all, defined in ../CMakeLists.txt) instead of compiling
# hand-picked production .cpp files.
# ==============================================================================

# The add_unit_test macro is inherited from ../CMakeLists.txt.

# ============================================================================
#  CA certificate path discovery  (filesystem access)
# ============================================================================

add_unit_test(cert_util_test SOURCE cert_util_test.cpp)
target_link_libraries(test_cert_util_test PRIVATE yaddnsc_net OpenSSL::Crypto)
target_compile_definitions(test_cert_util_test PRIVATE
    YADDNSC_TEST_BINARY="$<TARGET_FILE:test_cert_util_test>"
)

# No system trust files are modified. Discovery/default-directory adapters are
# isolated in this binary; the actual context factory and loader are linked.
add_unit_test(trust_fallback SOURCE trust_fallback_test.cpp)
target_link_libraries(test_trust_fallback PRIVATE yaddnsc_net OpenSSL::SSL OpenSSL::Crypto)
target_compile_definitions(test_trust_fallback PRIVATE
    YADDNSC_TEST_BINARY="$<TARGET_FILE:test_trust_fallback>"
)

# cert_util env-var hit — SEPARATE binary because discover_ca_bundle() caches
# its result on the first call in the process; the env-var-hit branch can only
# be reached when the first call sees a valid SSL_CERT_FILE.
add_unit_test(cert_util_override SOURCE cert_util_override_test.cpp)
target_link_libraries(test_cert_util_override PRIVATE yaddnsc_net OpenSSL::Crypto)
target_compile_definitions(test_cert_util_override PRIVATE
    YADDNSC_TEST_BINARY="$<TARGET_FILE:test_cert_util_override>"
)

# ============================================================================
#  Composition root — Composition::run_diagnostic golden paths for typed
#  requests (config show/test, driver list/info, dns resolver, interface,
#  info), incl. the parse → typed request round trip.
#
#  The pure CLI halves (parser, presenters, completion-script sync) live in
#  test/unit/cli/. Requires a built driver .so (simple) for the config-test
#  and driver command paths.
# ============================================================================

add_unit_test(cli SOURCE cli_test.cpp)
target_link_libraries(test_cli PRIVATE yaddnsc_prod_all yaddnsc_coro)
target_compile_definitions(test_cli PRIVATE
    TEST_DRIVER_DIR="${CMAKE_BINARY_DIR}/driver")
# simple.so must be built before the test runs (dlopen dependency).
add_dependencies(test_cli simple)
set_tests_properties(test_cli PROPERTIES
    ENVIRONMENT "${YADDNSC_TEST_ASAN_OPTIONS}")

# Process error boundaries — execution error ordering, logging initialization
# failure and stop-signal installation cleanup. Fault injection is isolated in
# this executable so global allocation and sigaction wrappers affect no others.
add_unit_test(bootstrap_error SOURCE bootstrap_error_test.cpp)
target_link_libraries(test_bootstrap_error PRIVATE yaddnsc_prod_all test_allocation_fault)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(test_bootstrap_error PRIVATE "LINKER:--wrap=sigaction")
    target_compile_definitions(test_bootstrap_error PRIVATE YADDNSC_TEST_WRAP_SIGACTION=1)
endif()

# ============================================================================
#  Coroutine transport (src/infrastructure/network/) — TCP echo, the shared Python
#  TLS echo server (with its throwaway self-signed bundle), UDP datagrams, the
#  DNS wire exchange over IPv6 loopback and scope-driven timeouts over real
#  loopback I/O.
# ============================================================================

add_unit_test(net_coro_component SOURCE net_coro_component_test.cpp)
target_link_libraries(test_net_coro_component PRIVATE yaddnsc_dns_bootstrap yaddnsc_dns OpenSSL::SSL OpenSSL::Crypto)
target_compile_definitions(test_net_coro_component PRIVATE
    TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/test/component/servers"
)

# Coroutine HTTP client and DNS subsystem over real loopback I/O: an in-process
# HTTP/1.1 server for plain TCP, and the shared Python dns/doh/dot servers for
# the classic, DoH and DoT paths.
add_unit_test(net_coro_io_component SOURCE net_coro_io_component_test.cpp)
target_link_libraries(test_net_coro_io_component PRIVATE yaddnsc_http yaddnsc_dns OpenSSL::SSL OpenSSL::Crypto)
target_compile_definitions(test_net_coro_io_component PRIVATE
    TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/test/component/servers"
)

add_unit_test(h2_component SOURCE h2_component_test.cpp)
target_link_libraries(test_h2_component PRIVATE yaddnsc_http yaddnsc_dns yaddnsc_nghttp2_headers yaddnsc_support_dl OpenSSL::SSL OpenSSL::Crypto)

# ============================================================================
#  mDNS — coroutine source over loopback multicast
#
#  A random-UUID hostname is never answered; the test proves the query goes out
#  and the 500 ms response window elapses. Serialized against
#  integration_scenarios, which also answers mDNS on 224.0.0.251:5353.
# ============================================================================

add_unit_test(mdns_coro SOURCE mdns_coro_test.cpp)
target_link_libraries(test_mdns_coro PRIVATE yaddnsc_ip_source yaddnsc_dns_codec yaddnsc_coro)
set_tests_properties(test_mdns_coro PROPERTIES RESOURCE_LOCK "mdns-multicast")

# Architecture guard regression cases use the same script as the CTest gate.
add_unit_test(architecture_guard_cases SOURCE architecture_guard_test.cpp)
target_compile_definitions(test_architecture_guard_cases PRIVATE
    YADDNSC_TEST_CMAKE="${CMAKE_COMMAND}"
    YADDNSC_TEST_GUARD="${PROJECT_SOURCE_DIR}/cmake/ArchitectureGuard.cmake"
)

# getifaddrs rendezvous lives in its own executable to isolate interposition.
add_unit_test(ip_source_offload SOURCE ip_source_offload_test.cpp)
target_link_libraries(test_ip_source_offload PRIVATE yaddnsc_ip_source)
set_tests_properties(test_ip_source_offload PROPERTIES TIMEOUT 15)

# Upstream GCC libasan's sendmmsg/recvmmsg interceptors assume glibc's 64-bit
# msghdr::msg_iovlen layout, whereas musl uses a 32-bit int plus an
# uninitialized 32-bit __pad1 field. OpenSSL QUIC's BIO_sendmmsg/BIO_recvmmsg
# passes a stack msghdr, causing libasan to read garbage as the iovec count and
# abort with AddressSanitizer: unknown-crash under musl + ASan. Non-ASan musl,
# glibc+ASan, macOS+ASan, and TSan builds still build and run this suite.
set(YADDNSC_QUIC_MUSL_ASAN OFF)
if (YADDNSC_LIBC_MUSL AND ((CMAKE_BUILD_TYPE STREQUAL "Debug" AND YADDNSC_SANITIZE_DEBUG)
                           OR CMAKE_BUILD_TYPE STREQUAL "Sanitizer"))
    set(YADDNSC_QUIC_MUSL_ASAN ON)
endif ()

if (YADDNSC_HAS_QUIC AND YADDNSC_HAS_QUIC_SERVER AND NOT YADDNSC_QUIC_MUSL_ASAN)
    # Loopback generic QUIC connection/stream component tests using OpenSSL 3.5's QUIC server.
    add_unit_test(quic_component SOURCE quic_component_test.cpp)
    target_link_libraries(test_quic_component PRIVATE yaddnsc_net yaddnsc_coro OpenSSL::SSL OpenSSL::Crypto)
    set_tests_properties(test_quic_component PROPERTIES TIMEOUT 120)

    # Loopback DNS over QUIC component tests using OpenSSL 3.5's QUIC server.
    add_unit_test(doq_component SOURCE doq_component_test.cpp)
    target_link_libraries(test_doq_component PRIVATE yaddnsc_dns yaddnsc_coro OpenSSL::SSL OpenSSL::Crypto)
    set_tests_properties(test_doq_component PROPERTIES TIMEOUT 120)
endif ()
