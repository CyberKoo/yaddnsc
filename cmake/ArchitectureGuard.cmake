# ==============================================================================
# Architecture guard — static boundary checks over the source tree
# ==============================================================================
# Registered as the ctest test `architecture_guard`. Textual include/pattern
# checks only — deliberately no full static-analysis framework.
#
# Usage: cmake -DPROJECT_SOURCE_DIR=<repo-root> -P ArchitectureGuard.cmake
# ==============================================================================

if (NOT DEFINED PROJECT_SOURCE_DIR)
    message(FATAL_ERROR "Run with: cmake -DPROJECT_SOURCE_DIR=<repo-root> -P ArchitectureGuard.cmake")
endif ()

set(violations "")

# guard_check(<description> <line_regex> <glob> [<glob>...])
# Appends one violation per line matching <line_regex> in the globbed files.
# Comment lines (//, /*, *) are ignored — matching prose is not a violation.
function(guard_check description line_regex)
    file(GLOB_RECURSE files RELATIVE ${PROJECT_SOURCE_DIR} ${ARGN})
    foreach (f ${files})
        file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX "${line_regex}")
        foreach (line ${lines})
            if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
                continue()
            endif ()
            string(STRIP "${line}" stripped)
            set(violations "${violations}\n  ${f}: ${description}\n      ${stripped}")
        endforeach ()
    endforeach ()
    set(violations "${violations}" PARENT_SCOPE)
endfunction()

set(INC_RE "^[ \t]*#[ \t]*include[ \t]*")

# Shared layer glob sets so every top-level module stays under cross-cutting guards.
set(NON_CORO_SRC_GLOBS
    ${PROJECT_SOURCE_DIR}/src/application/*.h
    ${PROJECT_SOURCE_DIR}/src/application/*.hpp
    ${PROJECT_SOURCE_DIR}/src/application/*.cpp
    ${PROJECT_SOURCE_DIR}/src/cli/*.h
    ${PROJECT_SOURCE_DIR}/src/cli/*.hpp
    ${PROJECT_SOURCE_DIR}/src/cli/*.cpp
    ${PROJECT_SOURCE_DIR}/src/composition/*.h
    ${PROJECT_SOURCE_DIR}/src/composition/*.hpp
    ${PROJECT_SOURCE_DIR}/src/composition/*.cpp
    ${PROJECT_SOURCE_DIR}/src/domain/*.h
    ${PROJECT_SOURCE_DIR}/src/domain/*.hpp
    ${PROJECT_SOURCE_DIR}/src/domain/*.cpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.cpp
    ${PROJECT_SOURCE_DIR}/src/support/*.h
    ${PROJECT_SOURCE_DIR}/src/support/*.hpp
    ${PROJECT_SOURCE_DIR}/src/support/*.cpp)

set(CONCURRENCY_GUARDED_GLOBS
    ${PROJECT_SOURCE_DIR}/src/application/*.h
    ${PROJECT_SOURCE_DIR}/src/application/*.hpp
    ${PROJECT_SOURCE_DIR}/src/application/*.cpp
    ${PROJECT_SOURCE_DIR}/src/composition/*.h
    ${PROJECT_SOURCE_DIR}/src/composition/*.hpp
    ${PROJECT_SOURCE_DIR}/src/composition/*.cpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.cpp)

set(DOWNSTREAM_OF_CLI_GLOBS
    ${PROJECT_SOURCE_DIR}/src/application/*.h
    ${PROJECT_SOURCE_DIR}/src/application/*.hpp
    ${PROJECT_SOURCE_DIR}/src/application/*.cpp
    ${PROJECT_SOURCE_DIR}/src/composition/*.h
    ${PROJECT_SOURCE_DIR}/src/composition/*.hpp
    ${PROJECT_SOURCE_DIR}/src/composition/*.cpp
    ${PROJECT_SOURCE_DIR}/src/coro/*.h
    ${PROJECT_SOURCE_DIR}/src/coro/*.hpp
    ${PROJECT_SOURCE_DIR}/src/coro/*.cpp
    ${PROJECT_SOURCE_DIR}/src/domain/*.h
    ${PROJECT_SOURCE_DIR}/src/domain/*.hpp
    ${PROJECT_SOURCE_DIR}/src/domain/*.cpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.cpp
    ${PROJECT_SOURCE_DIR}/src/support/*.h
    ${PROJECT_SOURCE_DIR}/src/support/*.hpp
    ${PROJECT_SOURCE_DIR}/src/support/*.cpp)

# Lower network primitives cannot assemble TLS implementations. HTTP resolves
# names only through an injected capability, never a concrete DNS backend.
guard_check("transport must not include TLS implementations (use network/factory)"
    "${INC_RE}[<\"]infrastructure/network/(tls|factory)/"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/network/transport/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/network/transport/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/network/transport/*.cpp)
guard_check("TLS must not include QUIC implementations (strict quic -> tls layering)"
    "${INC_RE}[<\"]infrastructure/network/quic/"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/network/tls/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/network/tls/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/network/tls/*.cpp)
guard_check("HTTP must not include concrete DNS implementations (inject HostResolver)"
    "${INC_RE}[<\"]infrastructure/dns/"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/http/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/http/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/http/*.cpp)
guard_check("HTTP protocol sub-layer must not depend on parent HTTP exchange/pool/types"
    "${INC_RE}[<\"]infrastructure/http/(types|exchange|connection_pool|h2_runtime|detail/|h2/|pool_key|pooled_connection|h1_connection|session_policy|retry_policy|hop_exchange|redirect|redirect_exchange|transport|wire_request)"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/http/protocol/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/http/protocol/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/http/protocol/*.cpp)

# HTTP internal headers (detail/ and h2/) are private to the HTTP module;
# external modules consume only the public headers under src/infrastructure/http/.
file(GLOB_RECURSE non_http_src_files RELATIVE ${PROJECT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/*.h
    ${PROJECT_SOURCE_DIR}/src/*.hpp
    ${PROJECT_SOURCE_DIR}/src/*.cpp)
list(FILTER non_http_src_files EXCLUDE REGEX "^src/infrastructure/http/")
foreach (f ${non_http_src_files})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX "${INC_RE}[<\"]infrastructure/http/(detail|h2)/")
    foreach (line ${lines})
        if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
            continue()
        endif ()
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${f}: HTTP internal headers are private to src/infrastructure/http/\n      ${stripped}")
    endforeach ()
endforeach ()

# nghttp2 headers are private to the runtime loader and HTTP/2 session files
# inside src/infrastructure/http/; nothing else in src/ or include/yaddnsc/ may
# include them.
file(GLOB_RECURSE nghttp2_guard_files RELATIVE ${PROJECT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/*.h
    ${PROJECT_SOURCE_DIR}/src/*.hpp
    ${PROJECT_SOURCE_DIR}/src/*.cpp
    ${PROJECT_SOURCE_DIR}/include/yaddnsc/*.h
    ${PROJECT_SOURCE_DIR}/include/yaddnsc/*.hpp)
list(FILTER nghttp2_guard_files EXCLUDE REGEX
    "^src/infrastructure/http/(h2_runtime\\.cpp|h2/(api\\.h|session\\.h|session\\.cpp))$")
foreach (f ${nghttp2_guard_files})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX "${INC_RE}[<\"]nghttp2/")
    foreach (line ${lines})
        if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
            continue()
        endif ()
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${f}: <nghttp2/...> is private to HTTP/2 runtime and session files\n      ${stripped}")
    endforeach ()
endforeach ()

# ------------------------------------------------------------------------------
# 1. domain: no infrastructure, upper layers, coro, third-party libraries or
#    cancellation plumbing (only support/ip_literal.h is permitted from support/)
#    support: pure host-internal utilities — no upper layers or third-party libs
# ------------------------------------------------------------------------------
guard_check("domain must not include upper layers, coro, infrastructure, third-party libraries, or CancellationToken"
    "${INC_RE}[<\"](application/|coro/|cli/|composition/|daemon/|infrastructure/|glaze/|spdlog/|CLI/|[^\">]*[Cc]ancellation[Tt]oken[^\">]*)"
    ${PROJECT_SOURCE_DIR}/src/domain/*.h
    ${PROJECT_SOURCE_DIR}/src/domain/*.hpp
    ${PROJECT_SOURCE_DIR}/src/domain/*.cpp)

file(GLOB_RECURSE domain_support_check_files RELATIVE ${PROJECT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/domain/*.h
    ${PROJECT_SOURCE_DIR}/src/domain/*.hpp
    ${PROJECT_SOURCE_DIR}/src/domain/*.cpp)
foreach (f ${domain_support_check_files})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX "${INC_RE}[<\"]support/")
    foreach (line ${lines})
        if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
            continue()
        endif ()
        if (line MATCHES "${INC_RE}\"support/ip_literal\\.h\"")
            continue()
        endif ()
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${f}: domain may include only support/ip_literal.h from support/\n      ${stripped}")
    endforeach ()
endforeach ()

guard_check("support must not depend on upper layers, coro, or third-party runtime libraries"
    "${INC_RE}[<\"](domain/|application/|infrastructure/|coro/|cli/|composition/|daemon/|openssl/|glaze/|spdlog/|CLI/)"
    ${PROJECT_SOURCE_DIR}/src/support/*.h
    ${PROJECT_SOURCE_DIR}/src/support/*.hpp
    ${PROJECT_SOURCE_DIR}/src/support/*.cpp)

# ------------------------------------------------------------------------------
# coro: like domain, the coroutine runtime is a base module. It must not depend
# on business/application/infrastructure layers or a logging backend — loop
# trace diagnostics leave through the injected Loop::TraceSink, and composition
# wires that sink to the central backend.
# ------------------------------------------------------------------------------
guard_check("the coroutine runtime must not include a logging backend (composition wires Loop::TraceSink)"
    "${INC_RE}[<\"]spdlog/"
    ${PROJECT_SOURCE_DIR}/src/coro/*.h
    ${PROJECT_SOURCE_DIR}/src/coro/*.hpp
    ${PROJECT_SOURCE_DIR}/src/coro/*.cpp)

guard_check("the coroutine runtime must not depend on business layers or third-party I/O"
    "${INC_RE}[<\"](domain/|application/|infrastructure/|cli/|composition/|daemon/|glaze/|CLI/|openssl/)"
    ${PROJECT_SOURCE_DIR}/src/coro/*.h
    ${PROJECT_SOURCE_DIR}/src/coro/*.hpp
    ${PROJECT_SOURCE_DIR}/src/coro/*.cpp)

# ------------------------------------------------------------------------------
# Public SDK/util headers under include/yaddnsc/ must never include host src/
# modules or host-only libraries.
# ------------------------------------------------------------------------------
guard_check("public headers under include/yaddnsc/ must not include host src/ modules"
    "${INC_RE}[<\"](src/|domain/|application/|infrastructure/|coro/|cli/|composition/|daemon/|support/|spdlog/|CLI/|magic_enum/)"
    ${PROJECT_SOURCE_DIR}/include/yaddnsc/*.h
    ${PROJECT_SOURCE_DIR}/include/yaddnsc/*.hpp)

# ------------------------------------------------------------------------------
# coro/detail is runtime-private. Host code bridging foreign threads into the
# runtime (custom awaitables, cancellation observers, group lifetime tokens)
# goes through the opaque primitives in coro/host.h instead of touching the
# waiter bookkeeping directly. Tests stay white-box and are not scanned here.
# ------------------------------------------------------------------------------
guard_check("coro detail headers are runtime-private outside src/coro (hosts use coro/host.h)"
    "${INC_RE}[<\"]coro/detail/"
    ${NON_CORO_SRC_GLOBS})

guard_check("coro detail types are runtime-private outside src/coro (hosts use coro/host.h)"
    "(^|[^A-Za-z_0-9])coro::detail"
    ${NON_CORO_SRC_GLOBS})

# ------------------------------------------------------------------------------
# 2. application: no infrastructure implementation headers or third-party I/O.
#    Only the listed public coroutine headers are allowed. Template headers may
#    include runtime internals themselves; application code cannot name them.
# ------------------------------------------------------------------------------
set(application_coro_headers
    async_mutex.hpp bounded_race.hpp cancel_scope.h cancel_slot.hpp cancelled.h checkpoint.hpp fwd.h group_error.h
    mutex_guard.hpp notification.hpp now.hpp nursery.hpp offload.hpp scope.hpp scope_outcome.hpp sleep.hpp task.hpp
    time.h with_nursery.hpp)
file(GLOB_RECURSE application_check_files RELATIVE ${PROJECT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/application/*.h
    ${PROJECT_SOURCE_DIR}/src/application/*.hpp
    ${PROJECT_SOURCE_DIR}/src/application/*.cpp)
foreach (f ${application_check_files})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX
        "${INC_RE}[<\"](infrastructure/|coro/|composition/|cli/|daemon/|spdlog/|glaze/|CLI/|magic_enum/|openssl/|dlfcn\\.h)")
    foreach (line ${lines})
        if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
            continue()
        endif ()
        if (line MATCHES "${INC_RE}[<\"]coro/([^\">]+)[\">]")
            list(FIND application_coro_headers "${CMAKE_MATCH_1}" public_header_index)
            if (NOT public_header_index EQUAL -1)
                continue()
            endif ()
        endif ()
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${f}: application may include only public coro headers, not infrastructure/spdlog/Glaze/CLI11/magic_enum/OpenSSL/dlopen\n      ${stripped}")
    endforeach ()
endforeach()

# Port headers are pure contracts, not the application's formatting/helper layer.
# Quoted includes and known source-root paths are internal; standard/third-party
# angle includes retain the application policy except for formatting facilities.
file(GLOB_RECURSE application_port_headers RELATIVE ${PROJECT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/application/ports/*.h
    ${PROJECT_SOURCE_DIR}/src/application/ports/*.hpp)
foreach (f ${application_port_headers})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX "${INC_RE}[<\"]")
    foreach (line ${lines})
        if (NOT line MATCHES "${INC_RE}([<\"])([^\">]+)[\">]")
            continue()
        endif ()
        set(delimiter "${CMAKE_MATCH_1}")
        set(include_path "${CMAKE_MATCH_2}")
        if (include_path MATCHES "^(fmt/|format$)")
            set(violations "${violations}\n  ${f}: port contracts must not include formatting implementations\n      ${line}")
        elseif (delimiter STREQUAL "\""
            OR include_path MATCHES "^(application|cli|composition|coro|daemon|domain|infrastructure|support)/"
            OR include_path MATCHES "^\\.")
            if (NOT include_path MATCHES "(^|/)\\.\\.?(/|$)")
                if (include_path MATCHES "^(domain/|application/ports/)")
                    continue()
                elseif (include_path MATCHES "^coro/(.+)$")
                    list(FIND application_coro_headers "${CMAKE_MATCH_1}" public_header_index)
                    if (NOT public_header_index EQUAL -1)
                        continue()
                    endif ()
                endif ()
            endif ()
            set(violations "${violations}\n  ${f}: port contracts may include only domain/, application/ports/ and public coro headers internally\n      ${line}")
        endif ()
    endforeach ()
endforeach ()
guard_check("port contracts must not define function-like macros (keep conveniences in application/log_macros.h)"
    "^[ \t]*#[ \t]*define[ \t]+[A-Za-z_][A-Za-z_0-9]*\\("
    ${PROJECT_SOURCE_DIR}/src/application/ports/*.h
    ${PROJECT_SOURCE_DIR}/src/application/ports/*.hpp)

# Reuse the same textual normalization for declarations and application uses.
function(guard_normalize_code path output)
    file(READ "${path}" code)
    # Strings first: a URL's // must not hide the rest of the line.
    string(REGEX REPLACE "\"[^\"\n]*\"" "\"\"" code "${code}")
    string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/" " " code "${code}")
    string(REGEX REPLACE "//[^\n]*" " " code "${code}")
    string(REGEX REPLACE "[ \t\r\n]+" " " code "${code}")
    string(REGEX REPLACE "[ ]*::[ ]*" "::" code "${code}")
    set(${output} "${code}" PARENT_SCOPE)
endfunction()

# Infrastructure type names are not identified by one historical concrete type.
# Harvest ordinary definitions throughout each header, across all scopes.
# Forward declarations alone do not count as definitions.
# ponytail: this is a name inventory, not ownership resolution; only application
# declarations outside brace blocks are checked against it (namespaces below).
file(GLOB_RECURSE infrastructure_type_headers
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.hpp)
set(infrastructure_defined_type_names "")
foreach (header ${infrastructure_type_headers})
    guard_normalize_code("${header}" infrastructure_code)
    string(REGEX MATCHALL "(class|struct) +[A-Za-z_][A-Za-z_0-9]* *(final *)?[:{]" definitions "${infrastructure_code}")
    foreach (definition ${definitions})
        string(REGEX REPLACE "^(class|struct) +([A-Za-z_][A-Za-z_0-9]*).*$" "\\2" type "${definition}")
        list(APPEND infrastructure_defined_type_names "${type}")
    endforeach ()
endforeach ()
list(REMOVE_DUPLICATES infrastructure_defined_type_names)

# These implementation namespace roots must not be named, imported, reopened or
# aliased by application code. coro has its own public API policy below.
set(infrastructure_namespaces "infrastructure|net|dns|http|ipsource|config|configuration|logging|plugin")

# Coroutine symbol boundary: normalize simple aliases to coro, then reject
# implementation types and namespace imports. Scope.cancel()/cancelled() and
# unrelated objects' release()/parent() methods remain valid.
foreach (f ${application_check_files})
    guard_normalize_code("${PROJECT_SOURCE_DIR}/${f}" application_code)
    if (application_code MATCHES "(^|[^A-Za-z_0-9])(${infrastructure_namespaces})::"
        OR application_code MATCHES "(^|[^A-Za-z_0-9])namespace (${infrastructure_namespaces}) *\\{"
        OR application_code MATCHES "using namespace *(::)?(${infrastructure_namespaces}) *;"
        OR application_code MATCHES "namespace [A-Za-z_][A-Za-z_0-9]* *= *(::)?(${infrastructure_namespaces}) *;")
        set(violations "${violations}\n  ${f}: application must not name or alias infrastructure namespaces (inject application ports)")
    endif ()
    # Check only declarations outside brace blocks. This avoids confusing
    # domain::SubdomainConfig with Config::SubdomainConfig, or app::Stream with
    # net::Stream. Retain a marker so a definition cannot become a declaration.
    set(application_outer_code "${application_code}")
    while (application_outer_code MATCHES "\\{[^{}]*\\}")
        string(REGEX REPLACE "\\{[^{}]*\\}" " @ " application_outer_code "${application_outer_code}")
    endwhile ()
    foreach (type ${infrastructure_defined_type_names})
        if (application_outer_code MATCHES "(^|[^A-Za-z_0-9])(class|struct) +${type} *;")
            set(violations "${violations}\n  ${f}: application must not forward-declare infrastructure concrete type ${type} (inject application ports)")
        endif ()
    endforeach ()

    # Iterate to handle aliases of aliases regardless of declaration order.
    set(alias_changed TRUE)
    while (alias_changed)
        set(alias_changed FALSE)
        if (application_code MATCHES "namespace ([A-Za-z_][A-Za-z_0-9]*) *= *(::)?coro *;")
            set(coro_alias "${CMAKE_MATCH_1}")
            string(REGEX REPLACE "namespace ${coro_alias} *= *(::)?coro *;" " " application_code "${application_code}")
            string(REGEX REPLACE "namespace ([A-Za-z_][A-Za-z_0-9]*) *= *(::)?${coro_alias} *;" "namespace \\1 = coro;" application_code "${application_code}")
            string(REGEX REPLACE "(^|[^A-Za-z_0-9])${coro_alias}::" "\\1coro::" application_code "${application_code}")
            set(alias_changed TRUE)
        endif ()
    endwhile ()

    set(coro_internal_types "detail|Context|GetContext|PromiseBase|TaskPromise|TaskAwaiter|FinalSuspend|TaskAccess|WaitOperation|WaitCore|NextAwaitable|NextWaiter|CancelSubscription|TimerNode|CancelCause|LoopAccess|ScopeAccess|ExecutionRecord|ExecutionPhase|Activation|ResultState|ResultStateBase|ResultProduction|ResultContent|ResultConsumption|ChildEntry|ChildEntryBase|NurseryState|NurseryLifetime|NurseryAccess|WaitPhase|CancelAction|SubscriptionAccess|IntrusiveList|IntrusiveHook|ForwardList|ForwardHook|Loop|Clock|SystemClock|ManualClock|FdAwaitable|FdEntry|ResultBox")
    if (application_code MATCHES "(^|[^A-Za-z_0-9])coro::(${coro_internal_types})([^A-Za-z_0-9]|$)"
        OR application_code MATCHES "using namespace *(::)?coro([ ;:]|$)"
        OR application_code MATCHES "namespace [A-Za-z_][A-Za-z_0-9]* *= *(::)?coro::"
        OR application_code MATCHES "::promise_type([^A-Za-z_0-9]|$)")
        set(violations "${violations}\n  ${f}: application must use public coro APIs, not runtime types/context or namespace imports")
    endif ()

    # Loop scheduling/registration and CancelScope subscription bookkeeping are
    # private members reached through coro::detail::LoopAccess / ScopeAccess.
    # cancel() and throw_if_cancelled() are public scope operations and stay
    # allowed. These names also cover unrelated objects' release()/parent() methods.
    if (application_code MATCHES "(\\.|->|::) *(add_subscriber|remove_subscriber|timeout_action|bind_context|absorbs)([^A-Za-z_0-9]|$)")
        set(violations "${violations}\n  ${f}: application must not call coroutine waiter/context management methods")
    endif ()
endforeach ()

# ------------------------------------------------------------------------------
# 3. plugins: SDK only — no host src/ modules, no legacy utility headers,
#    no spdlog (logging goes through Host Services)
# ------------------------------------------------------------------------------
guard_check("plugins must not include host src/ module headers"
    "${INC_RE}[<\"](\\.\\./|yaddnsc/util/|(core|application|infrastructure|domain|config|network|http_client|cli|composition|daemon|dns|ip_source|util|support)/)"
    ${PROJECT_SOURCE_DIR}/driver/*.h
    ${PROJECT_SOURCE_DIR}/driver/*.hpp
    ${PROJECT_SOURCE_DIR}/driver/*.cpp)

guard_check("plugins must not include legacy utility headers (use yaddnsc/sdk/*)"
    "${INC_RE}[<\"](CORE_LOG[^\">]*|core_logger[^\">]*|form_encode\\.h|xml_raii\\.h|uri\\.h|fmt\\.hpp|string_util\\.hpp|HttpClient[^\">]*|spdlog/[^\">]*)[\">]"
    ${PROJECT_SOURCE_DIR}/driver/*.h
    ${PROJECT_SOURCE_DIR}/driver/*.hpp
    ${PROJECT_SOURCE_DIR}/driver/*.cpp)

# ------------------------------------------------------------------------------
# 4. driver_abi.h stays pure C (C standard headers only)
# ------------------------------------------------------------------------------
set(ABI_HEADER ${PROJECT_SOURCE_DIR}/include/yaddnsc/sdk/driver_abi.h)
file(STRINGS ${ABI_HEADER} abi_includes REGEX "${INC_RE}[<\"]")
foreach (line ${abi_includes})
    if (NOT line MATCHES "^[ \t]*#[ \t]*include[ \t]*<(stddef\\.h|stdint\\.h|stdbool\\.h)>[ \t]*$")
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  include/yaddnsc/sdk/driver_abi.h: C ABI header must include only C standard headers\n      ${stripped}")
    endif ()
endforeach ()

# ------------------------------------------------------------------------------
# 5. no parallel HTTP types (net::http types + the HttpClient port are the
#    single implementation; the plugin SDK's own ABI DTOs are the sanctioned
#    plugin-side surface and are excluded)
# ------------------------------------------------------------------------------
file(GLOB_RECURSE http_check_files RELATIVE ${PROJECT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/*.h
    ${PROJECT_SOURCE_DIR}/src/*.hpp
    ${PROJECT_SOURCE_DIR}/src/*.cpp
    ${PROJECT_SOURCE_DIR}/include/*.h
    ${PROJECT_SOURCE_DIR}/include/*.hpp)
list(FILTER http_check_files EXCLUDE REGEX "^include/yaddnsc/sdk/")
foreach (f ${http_check_files})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX "(class|struct)[ \t]+(HttpTransport|HttpRequest|HttpResponse)[ \t\n{]")
    foreach (line ${lines})
        if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
            continue()
        endif ()
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${f}: no parallel HTTP types (use src/infrastructure/http/types.h)\n      ${stripped}")
    endforeach ()
endforeach ()

# ------------------------------------------------------------------------------
# 6. host code must not cross the plugin boundary with the plugin-side C++
#    helper (the host speaks driver_abi.h only)
# ------------------------------------------------------------------------------
guard_check("host code must not include the plugin-side SDK helper driver.hpp"
    "${INC_RE}[<\"]yaddnsc/sdk/driver\\.hpp"
    ${PROJECT_SOURCE_DIR}/src/*.h
    ${PROJECT_SOURCE_DIR}/src/*.hpp
    ${PROJECT_SOURCE_DIR}/src/*.cpp)

guard_check("plugin host must use coro/host.h instead of coro/loop.h"
    "${INC_RE}[<\"]coro/loop\\.h[\">]"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/plugin/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/plugin/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/plugin/*.cpp)

# ------------------------------------------------------------------------------
# 7. no -rdynamic / export-dynamic backfill: plugins must not resolve host
#    symbols (comment lines are ignored)
#
#    ENABLE_EXPORTS is deliberately *not* matched here. It is an ordinary CMake
#    target property that test fixtures and shared-library targets legitimately
#    set, and this textual check cannot tell a plugin host from a test binary.
#    Exporting symbols from the production executable stays a review item (see
#    cmake/Executable.cmake), not a name ban.
# ------------------------------------------------------------------------------
file(GLOB_RECURSE cmake_files RELATIVE ${PROJECT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/CMakeLists.txt
    ${PROJECT_SOURCE_DIR}/cmake/*.cmake
    ${PROJECT_SOURCE_DIR}/driver/*/CMakeLists.txt
    ${PROJECT_SOURCE_DIR}/test/*/CMakeLists.txt)
# The guard script itself contains these patterns as literals.
list(FILTER cmake_files EXCLUDE REGEX "^cmake/ArchitectureGuard\\.cmake$")
# The recursive root pattern also matches scratch CMakeLists.txt generated by
# in-tree build dirs (e.g. sdk-consumer-check try-compiles) — never scan those.
list(FILTER cmake_files EXCLUDE REGEX "^build[^/]*/")
foreach (f ${cmake_files})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX "rdynamic|export-dynamic|dynamic_lookup")
    foreach (line ${lines})
        if (NOT line MATCHES "^[ \t]*#")
            string(STRIP "${line}" stripped)
            set(violations "${violations}\n  ${f}: plugins must not resolve host symbols (no -rdynamic/export-dynamic)\n      ${stripped}")
        endif ()
    endforeach ()
endforeach ()

# ------------------------------------------------------------------------------
# 8. DNS sub-layers stay strictly ordered:
#    - endpoint/ and codec/ sit below network/HTTP/coro/transport/bootstrap;
#    - transport/ sits below bootstrap/ and resolver/;
#    - endpoint/, codec/, transport/ and bootstrap/ must not depend on resolver/;
#    - nothing in dns/ pulls in plugin/ or direct openssl/ headers.
# ------------------------------------------------------------------------------
guard_check("shared DNS sub-layers must not depend on resolver facades"
    "${INC_RE}[<\"]infrastructure/dns/resolver/"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/endpoint/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/endpoint/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/endpoint/*.cpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/codec/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/codec/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/codec/*.cpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/transport/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/transport/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/transport/*.cpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/bootstrap/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/bootstrap/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/bootstrap/*.cpp)

guard_check("DNS transport sub-layer must not depend on bootstrap"
    "${INC_RE}[<\"]infrastructure/dns/bootstrap/"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/transport/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/transport/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/transport/*.cpp)

guard_check("DNS endpoint and codec sub-layers must not depend on network/HTTP/coro/transport/bootstrap"
    "${INC_RE}[<\"](infrastructure/network/|infrastructure/http/|infrastructure/dns/transport/|infrastructure/dns/bootstrap/|coro/)"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/endpoint/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/endpoint/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/endpoint/*.cpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/codec/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/codec/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/codec/*.cpp)

guard_check("DNS module must not depend on plugin/OpenSSL (layering)"
    "${INC_RE}[<\"](infrastructure/plugin/|openssl/)"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/dns/*.cpp)

guard_check("system IP-source helpers must not depend on application, DNS codec, async IP sources, HTTP, or coro"
    "${INC_RE}[<\"](application/|infrastructure/dns/codec/|infrastructure/ip_source/(adapter|system_network_interfaces|detail/|source/)|infrastructure/http/|coro/)"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/ip_source/system/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/ip_source/system/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/ip_source/system/*.cpp)

file(GLOB_RECURSE ip_source_non_system_files RELATIVE ${PROJECT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/infrastructure/ip_source/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/ip_source/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/ip_source/*.cpp)
list(FILTER ip_source_non_system_files EXCLUDE REGEX "^src/infrastructure/ip_source/system/")
foreach (f ${ip_source_non_system_files})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX "${INC_RE}<(net/if\\.h|ifaddrs\\.h)>")
    foreach (line ${lines})
        if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
            continue()
        endif ()
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${f}: async IP sources must not include raw POSIX interface headers directly\n      ${stripped}")
    endforeach ()
endforeach ()

# ------------------------------------------------------------------------------
# 9. Concurrency is an implementation detail of the coroutine runtime. A direct
#     <thread>, <future> or BS::thread_pool include is allowed only in the
#     runtime (src/coro/) and in the single place that must hand
#     a result back across the synchronous plugin ABI boundary
#     (src/infrastructure/plugin/sync/bridge.*). Everywhere else in the
#     application / infrastructure / composition layers, route the work through
#     coro::offload or a coro::Task. The plugin boundary (driver/) is a separate
#     binary boundary and is deliberately not checked; src/support/ is a generic
#     utility layer and is also not checked.
#
#     Scope: this is an include check, so it sees <thread>/<future>/BS_thread_pool
#     only. It cannot see a raw pthread_create()/clone(), and <pthread.h> is
#     legitimately included for pthread_sigmask (net/tls_stream.cpp). C-level
#     thread creation therefore stays a review item under the Concurrency rule
#     in rules/04, not something this check proves.
# ------------------------------------------------------------------------------
file(GLOB_RECURSE concurrency_check_files RELATIVE ${PROJECT_SOURCE_DIR}
    ${CONCURRENCY_GUARDED_GLOBS})
# The runtime itself (src/coro/) is deliberately not globbed: that is where
# these facilities belong.
list(FILTER concurrency_check_files EXCLUDE REGEX "^src/infrastructure/plugin/sync/bridge\\.(h|cpp)$")
foreach (f ${concurrency_check_files})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} lines REGEX "${INC_RE}[<\"]((thread|future)>|BS_thread_pool)")
    foreach (line ${lines})
        if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
            continue()
        endif ()
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${f}: threads, futures and thread pools belong to the coroutine runtime (use coro::offload / coro::Task)\n      ${stripped}")
    endforeach ()
endforeach()

# ------------------------------------------------------------------------------
# 10. Regression guard for a deleted design. The legacy per-operation
#     cancellation token is gone: cancellation is scope state reached through
#     checkpoints (see the Concurrency rule in rules/04). The two removed type
#     names and the removed header must not reappear under src/.
#
#     Matched on whole identifiers only, so unrelated names that merely contain
#     the substring (a `cancellation_source_count` local, a config key) are not
#     flagged. Full-line comments are already exempt; keep free-standing notes
#     about the migration on their own comment line.
# ------------------------------------------------------------------------------
guard_check("the legacy cancellation token must not reappear (cancellation is scope state)"
    "(^|[^A-Za-z_0-9])Cancellation(Token|Source)([^A-Za-z_0-9]|$)|cancellation_token\\.hpp"
    ${PROJECT_SOURCE_DIR}/src/*.h
    ${PROJECT_SOURCE_DIR}/src/*.hpp
    ${PROJECT_SOURCE_DIR}/src/*.cpp)

# ------------------------------------------------------------------------------
# 11. rules/ states discipline, docs/ states project facts. A normative rule
#     that names a project source path or a project symbol has to be edited
#     every time that path or symbol is renamed, so the fact belongs in an
#     owner document and the rule states the principle plus a link instead.
#
#     See "Documentation Maintenance" in rules/04. Scope and limits:
#       - rules/05-examples.md is excluded: it is explicitly non-normative and
#         pointing at real files is its purpose.
#     - path references must be backtick-quoted, which is how rules/ cites them;
#       prose like "Build/test/CI" is not a path. Links to docs/, AGENTS.md and
#         the guard's own test name are fine: those defer to an owner document
#         rather than restate a fact.
#       - CMake's regex engine has no \b, so identifier edges are spelled out.
#       - this is a textual check over paths and qualified symbols. A rule that
#         names a project fact in prose without a path or a `ns::symbol` still
#         needs review; the check does not prove that rules/ is fact-free.
# ------------------------------------------------------------------------------
set(rules_check_files
    01-language-and-build.md 02-implementation.md 03-error-handling.md
    04-quality-and-process.md)
string(CONCAT rules_project_ref
    "\`((src|include/yaddnsc|driver|test|cmake)/[A-Za-z0-9_./-]*)\`"
    "|((^|[^A-Za-z_0-9])(coro|app|domain|net|dns|configuration)::[A-Za-z_])"
    "|((^|[^A-Za-z_0-9])(YLOG|SPDLOG|YADDNSC)_[A-Z_])"
    "|((^|[^A-Za-z0-9_])[A-Z][A-Z_]*_BUDGET([^A-Za-z0-9_]|$))")
foreach (rf ${rules_check_files})
    if (NOT EXISTS ${PROJECT_SOURCE_DIR}/rules/${rf})
        continue()
    endif ()
    file(STRINGS ${PROJECT_SOURCE_DIR}/rules/${rf} lines REGEX "${rules_project_ref}")
    foreach (line ${lines})
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  rules/${rf}: a normative rule must not name a project path or symbol; state the principle and link the owner document\n      ${stripped}")
    endforeach ()
endforeach ()

# ------------------------------------------------------------------------------
# 12. Logging entry points do not cross layers. The application layer logs
#     through its formatting convenience macros; infrastructure logs through
#     spdlog directly (see the logging entry point table in
#     docs/architecture.md). Holding an application port below is legitimate —
#     the plugin host forwards plugin log records through the injected logger —
#     so only the convenience macros are rejected here, not the port.
#
#     Textual, like the other checks: it sees the include and the macro
#     invocation. Reimplementing the same call against the port directly
#     (logger.log(app::LogLevel::WARN, ...)) is not matched and stays a review
#     item.
# ------------------------------------------------------------------------------
guard_check("infrastructure must not include the application logging convenience macros (log through spdlog)"
    "${INC_RE}[<\"][^>\"]*application/log_macros\\.h[\">]"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.cpp)

guard_check("infrastructure must not use the application logging convenience macros (log through spdlog)"
    "(^|[^A-Za-z_0-9])YLOG_[A-Z_]+\\("
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/*.cpp)

# ------------------------------------------------------------------------------
# 13. C++ code does not use the deprecated C headers. The C++ spelling
#     (<cstdint>, <cstddef>, ...) is the project convention; the C spelling
#     puts the names in the global namespace and is what
#     modernize-deprecated-headers rejects. That check only inspects the main
#     file, so a header could keep the C spelling unnoticed — this check
#     covers every translation unit.
#
#     Two exemptions, both deliberate:
#       - the plugin C ABI header, which is compiled as C11 and must stay
#         C-compatible (see check 4);
#       - the frozen ABI baseline, which must not be edited.
# ------------------------------------------------------------------------------
set(DEPRECATED_C_HEADERS
    "assert|complex|ctype|errno|fenv|float|inttypes|iso646|limits|locale|math|setjmp|signal|stdalign|stdarg|stdbool|stddef|stdint|stdio|stdlib|stdnoreturn|string|tgmath|time|uchar|wchar|wctype")
file(GLOB_RECURSE cxx_translation_units
    ${PROJECT_SOURCE_DIR}/src/*.h
    ${PROJECT_SOURCE_DIR}/src/*.hpp
    ${PROJECT_SOURCE_DIR}/src/*.cpp
    ${PROJECT_SOURCE_DIR}/include/*.h
    ${PROJECT_SOURCE_DIR}/include/*.hpp
    ${PROJECT_SOURCE_DIR}/driver/*.h
    ${PROJECT_SOURCE_DIR}/driver/*.hpp
    ${PROJECT_SOURCE_DIR}/driver/*.cpp
    ${PROJECT_SOURCE_DIR}/test/*.h
    ${PROJECT_SOURCE_DIR}/test/*.hpp
    ${PROJECT_SOURCE_DIR}/test/*.cpp)
foreach (f ${cxx_translation_units})
    file(RELATIVE_PATH rel ${PROJECT_SOURCE_DIR} ${f})
    if (rel MATCHES "^include/yaddnsc/sdk/driver_abi\\.h$" OR rel MATCHES "^test/plugin/abi_baseline/")
        continue()
    endif ()
    file(STRINGS ${f} cxx_include_lines REGEX "^[ \t]*#[ \t]*include[ \t]*<(${DEPRECATED_C_HEADERS})\\.h>")
    foreach (line ${cxx_include_lines})
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${rel}: C++ code must use the C++ header form, not the deprecated C header\n      ${stripped}")
    endforeach ()
endforeach ()

# ------------------------------------------------------------------------------
# 14. Argument parsing belongs to the CLI entry. Downstream execution consumes
#     semantic application requests, not the parser or its request variant.
# ------------------------------------------------------------------------------
guard_check("command-line parsing belongs to the CLI entry (use semantic application requests downstream)"
    "${INC_RE}[<\"]cli/(command|parser)\\.h"
    ${DOWNSTREAM_OF_CLI_GLOBS})

# ------------------------------------------------------------------------------
# 15. The CLI layer is an input/output adapter. It cannot enter composition or
#     the long-running daemon, and it formats views prepared by composition.
#     Daemon, shared composition and one-shot diagnostics stay isolated from
#     each other's unrelated concerns.
# ------------------------------------------------------------------------------
guard_check("the CLI adapter must not include execution entry points"
    "${INC_RE}[<\"]composition/"
    ${PROJECT_SOURCE_DIR}/src/cli/*.h
    ${PROJECT_SOURCE_DIR}/src/cli/*.hpp
    ${PROJECT_SOURCE_DIR}/src/cli/*.cpp)

guard_check("the daemon mode must not include CLI or one-shot diagnostic composition"
    "${INC_RE}[<\"](cli/|composition/diagnostics/)"
    ${PROJECT_SOURCE_DIR}/src/composition/daemon/*.h
    ${PROJECT_SOURCE_DIR}/src/composition/daemon/*.hpp
    ${PROJECT_SOURCE_DIR}/src/composition/daemon/*.cpp)

guard_check("daemon synchronous startup must not include coroutine runtime or loop-host headers"
    "${INC_RE}[<\"](coro/|composition/shared/(traced_loop\\.h|gateway_host\\.hpp))"
    ${PROJECT_SOURCE_DIR}/src/composition/daemon/startup.h
    ${PROJECT_SOURCE_DIR}/src/composition/daemon/startup.hpp
    ${PROJECT_SOURCE_DIR}/src/composition/daemon/startup.cpp)

guard_check("shared composition must not include CLI, diagnostics or daemon"
    "${INC_RE}[<\"](cli/|composition/diagnostics/|composition/daemon/)"
    ${PROJECT_SOURCE_DIR}/src/composition/shared/*.h
    ${PROJECT_SOURCE_DIR}/src/composition/shared/*.hpp
    ${PROJECT_SOURCE_DIR}/src/composition/shared/*.cpp)

guard_check("one-shot diagnostics must not include daemon"
    "${INC_RE}[<\"]composition/daemon/"
    ${PROJECT_SOURCE_DIR}/src/composition/diagnostics/*.h
    ${PROJECT_SOURCE_DIR}/src/composition/diagnostics/*.hpp
    ${PROJECT_SOURCE_DIR}/src/composition/diagnostics/*.cpp)


guard_check("the CLI layer must not include infrastructure/ (parse in the composition root)"
    "${INC_RE}[<\"]infrastructure/"
    ${PROJECT_SOURCE_DIR}/src/cli/*.h
    ${PROJECT_SOURCE_DIR}/src/cli/*.hpp
    ${PROJECT_SOURCE_DIR}/src/cli/*.cpp)

# ------------------------------------------------------------------------------
# 16. The plugin host does not read or validate the configuration file: it is
#     handed its settings. Depending on the configuration module would let
#     the plugin layer grow a second configuration path.
# ------------------------------------------------------------------------------
guard_check("the plugin host must not include the configuration module (it is handed its settings)"
    "${INC_RE}[<\"]infrastructure/config/"
    ${PROJECT_SOURCE_DIR}/src/infrastructure/plugin/*.h
    ${PROJECT_SOURCE_DIR}/src/infrastructure/plugin/*.hpp
    ${PROJECT_SOURCE_DIR}/src/infrastructure/plugin/*.cpp)

# ------------------------------------------------------------------------------
# 17. Public headers under include/yaddnsc/ use angle brackets (<yaddnsc/...>),
#     while host-internal headers under src/ use quotes ("...").
# ------------------------------------------------------------------------------
guard_check("public headers under include/yaddnsc/ must use angle brackets (<yaddnsc/...>)"
    "${INC_RE}\"yaddnsc/"
    ${PROJECT_SOURCE_DIR}/src/*.h
    ${PROJECT_SOURCE_DIR}/src/*.hpp
    ${PROJECT_SOURCE_DIR}/src/*.cpp
    ${PROJECT_SOURCE_DIR}/include/*.h
    ${PROJECT_SOURCE_DIR}/include/*.hpp
    ${PROJECT_SOURCE_DIR}/driver/*.h
    ${PROJECT_SOURCE_DIR}/driver/*.hpp
    ${PROJECT_SOURCE_DIR}/driver/*.cpp
    ${PROJECT_SOURCE_DIR}/test/*.h
    ${PROJECT_SOURCE_DIR}/test/*.hpp
    ${PROJECT_SOURCE_DIR}/test/*.cpp)

# ------------------------------------------------------------------------------
# 18. Cross-platform POSIX portability: Linux/GNU-only socket flags, syscalls,
#     and headers (missing or incompatible on macOS/Darwin) are forbidden across
#     src/, include/, driver/, and test/ outside the designated platform adapter
#     files that guard them properly.
# ------------------------------------------------------------------------------
file(GLOB_RECURSE portability_check_files RELATIVE ${PROJECT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/*.h
    ${PROJECT_SOURCE_DIR}/src/*.hpp
    ${PROJECT_SOURCE_DIR}/src/*.cpp
    ${PROJECT_SOURCE_DIR}/include/*.h
    ${PROJECT_SOURCE_DIR}/include/*.hpp
    ${PROJECT_SOURCE_DIR}/driver/*.h
    ${PROJECT_SOURCE_DIR}/driver/*.hpp
    ${PROJECT_SOURCE_DIR}/driver/*.cpp
    ${PROJECT_SOURCE_DIR}/test/*.h
    ${PROJECT_SOURCE_DIR}/test/*.hpp
    ${PROJECT_SOURCE_DIR}/test/*.cpp)
list(FILTER portability_check_files EXCLUDE REGEX
    "^(src/coro/detail/pipe\\.cpp|src/infrastructure/network/transport/(socket_ops|multicast)\\.cpp|src/infrastructure/network/tls/stream\\.cpp|src/infrastructure/ip_source/system/ipv6_flags\\.cpp|test/unit/coro/stop_signals_test\\.cpp|test/unit/infrastructure/ip_source/mdns_query_test\\.cpp|test/component/architecture_guard_test\\.cpp|test/plugin/abi_baseline/)")
set(LINUX_ONLY_HEADER_RE
    "${INC_RE}[<\"](linux/|sys/(epoll|eventfd|timerfd|signalfd|inotify|prctl|sendfile)\\.h)")
set(LINUX_ONLY_API_RE
    "(^|[^A-Za-z_0-9])(SOCK_NONBLOCK|SOCK_CLOEXEC|MSG_NOSIGNAL|SO_BINDTODEVICE|AF_NETLINK|IN_CLOEXEC|IN_NONBLOCK)([^A-Za-z_0-9]|$)|(^|[^A-Za-z_0-9])(accept4|pipe2|dup3|ppoll|recvmmsg|sendmmsg|epoll_create|epoll_create1|epoll_ctl|epoll_wait|epoll_pwait|eventfd|timerfd_create|timerfd_settime|timerfd_gettime|signalfd|inotify_init|inotify_init1|inotify_add_watch|prctl|sigtimedwait|clock_nanosleep|memrchr|strchrnul|explicit_bzero|pthread_setname_np)[ \t]*\\(")
foreach (f ${portability_check_files})
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} linux_hdr_lines ENCODING UTF-8 REGEX "${LINUX_ONLY_HEADER_RE}")
    foreach (line ${linux_hdr_lines})
        if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
            continue()
        endif ()
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${f}: Linux-only header is forbidden outside platform adapters (breaks macOS)\n      ${stripped}")
    endforeach ()
    file(STRINGS ${PROJECT_SOURCE_DIR}/${f} linux_api_lines ENCODING UTF-8 REGEX "${LINUX_ONLY_API_RE}")
    foreach (line ${linux_api_lines})
        if (line MATCHES "^[ \t]*(//|/\\*|\\*)")
            continue()
        endif ()
        string(STRIP "${line}" stripped)
        set(violations "${violations}\n  ${f}: Linux/GNU-only POSIX extension is forbidden outside platform adapters (breaks macOS; use portable POSIX or socket_ops/loopback helpers)\n      ${stripped}")
    endforeach ()
endforeach ()

# ------------------------------------------------------------------------------
# Verdict
# ------------------------------------------------------------------------------
if (violations)
    message(FATAL_ERROR "Architecture guard violations:${violations}\n")
endif ()

message(STATUS "Architecture guard: OK (domain/coro/application/plugin/SDK/layering/concurrency/token/rules/logging/deprecated-C-header/cli-boundary/plugin-config/public-include/portability checks passed)")
