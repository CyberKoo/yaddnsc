// Exercise the actual CMake guard against isolated source trees.
//
// This is the regression suite for cmake/ArchitectureGuard.cmake: each case
// builds a synthetic source tree in a temp directory and runs the guard script
// against it, proving a violation pattern is rejected (or a clean tree
// accepted). It complements, and does not duplicate, the top-level CTest entry
// `architecture_guard`, which runs the same script once over the real source
// tree as a gate.
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "component/process_test_support.hpp"

namespace {

/// Point stdout and stderr at @p path for the forked guard run. Used only
/// between fork() and exec(), so the raw descriptor is closed by hand rather
/// than through a smart pointer.
bool redirect_stdout_and_stderr_to(const char* path) {
    const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd == -1) {
        return false;
    }
    const bool ok = ::dup2(fd, STDOUT_FILENO) != -1 && ::dup2(STDOUT_FILENO, STDERR_FILENO) != -1;
    ::close(fd);
    return ok;
}

struct GuardCase {
    const char* name;
    const char* source;
    bool allowed;
    const char* path{"src/application/probe.cpp"};
    const char* expected_diagnostic{nullptr};
};

class ApplicationCoroGuard : public ::testing::TestWithParam<GuardCase> {};

TEST_P(ApplicationCoroGuard, Check_Source_EnforcesPublicBoundary) {
    const GuardCase& test = GetParam();
    ComponentTest::TempDirectory dir{(std::filesystem::temp_directory_path() / "yaddnsc-guard-XXXXXX").string()};
    std::filesystem::create_directories((dir.path() / test.path).parent_path());
    std::filesystem::create_directories(dir.path() / "include/yaddnsc/sdk");
    // Other architecture checks require the SDK header to exist.
    std::ofstream(dir.path() / "include/yaddnsc/sdk/driver_abi.h") << "#include <stdint.h>\n";
    std::filesystem::create_directories(dir.path() / "src/infrastructure/probe");
    std::ofstream(dir.path() / "src/infrastructure/probe/types.h") << R"(
// class CommentOnlyBackend {};
/* struct AnotherCommentOnlyBackend {}; */
namespace domain { class InetAddress; }
namespace app { class NetworkInterfacesPort; }
class NetworkInterfaces {};
class RenamedBackend final : public app::NetworkInterfacesPort {};
struct BackendState {};
class BorrowedForwardOnly;
namespace net { class Stream {}; }
namespace config { struct SubdomainConfig {}; }
)";
    std::ofstream(dir.path() / test.path) << test.source;
    const auto output = dir.path() / "output.txt";
    const std::string root_argument = "-DPROJECT_SOURCE_DIR=" + dir.path().string();

    const pid_t pid = ::fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
        if (!redirect_stdout_and_stderr_to(output.c_str())) {
            ::_exit(126);
        }
        ::execl(YADDNSC_TEST_CMAKE, YADDNSC_TEST_CMAKE, root_argument.c_str(), "-P", YADDNSC_TEST_GUARD, nullptr);
        ::_exit(127);
    }
    int status = 0;
    pid_t waited;
    do {
        waited = ::waitpid(pid, &status, 0);
    } while (waited == -1 && errno == EINTR);
    ASSERT_EQ(waited, pid);
    ASSERT_TRUE(WIFEXITED(status));
    const int exit_code = WEXITSTATUS(status);
    ASSERT_NE(exit_code, 126);
    ASSERT_NE(exit_code, 127);
    std::ifstream stream{output};
    const std::string diagnostic{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
    EXPECT_EQ(exit_code == 0, test.allowed) << diagnostic;
    if (!test.allowed) {
        EXPECT_NE(diagnostic.find(test.path), std::string::npos) << diagnostic;
    }
    if (test.expected_diagnostic != nullptr) {
        EXPECT_NE(diagnostic.find(test.expected_diagnostic), std::string::npos) << diagnostic;
    }
}

INSTANTIATE_TEST_SUITE_P(
    PublicApi, ApplicationCoroGuard,
    ::testing::Values(
        GuardCase{"PublicHeaders", R"(#include "coro/task.hpp"
#include "coro/nursery.hpp"
#include "coro/with_nursery.hpp"
#include "coro/scope.hpp"
#include "coro/now.hpp"
#include "coro/time.h"
#include "coro/fwd.h"
#include "coro/cancel_scope.h"
#include "coro/sleep.hpp"
#include "coro/cancelled.h"
#include "coro/checkpoint.hpp"
#include "coro/offload.hpp"
#include "coro/async_mutex.hpp"
)",
                  true},
        GuardCase{"PortContractsAndAggregation", R"(#ifndef YADDNSC_APPLICATION_PORTS_PROBE_H
#define YADDNSC_APPLICATION_PORTS_PROBE_H
#include <expected>
#include "domain/config/runtime.h"
#include "application/ports/log.h"
#include <application/ports/network_interfaces.h>
#include "coro/task.hpp"
#include <coro/cancel_scope.h>
namespace app {
class ProbePort { public: virtual ~ProbePort() = default; };
class OtherPort { public: virtual ~OtherPort() = default; };
struct ProbePorts { ProbePort& probe; OtherPort& other; };
}
#endif // YADDNSC_APPLICATION_PORTS_PROBE_H
)",
                  true, "src/application/ports/probe.h"},
        GuardCase{"PortFmtHeader", "#include <fmt/format.h>\n", false, "src/application/ports/log.h",
                  "must not include formatting implementations"},
        GuardCase{"PortQuotedFmtHeader", "#include \"fmt/core.h\"\n", false, "src/application/ports/probe.hpp"},
        GuardCase{"PortStandardFormat", "#include <format>\n", false, "src/application/ports/probe.h",
                  "must not include formatting implementations"},
        GuardCase{"PortSupportFmt", "#include \"support/fmt.hpp\"\n", false, "src/application/ports/log.h",
                  "port contracts may include only"},
        GuardCase{"PortAngleSupportFmt", "#include <support/fmt.hpp>\n", false, "src/application/ports/probe.h"},
        GuardCase{"PortLoggingConvenience", "#include \"application/log_macros.h\"\n", false,
                  "src/application/ports/log.h", "port contracts may include only"},
        GuardCase{"PortApplicationHeader", "#include \"application/services.h\"\n", false,
                  "src/application/ports/probe.h"},
        GuardCase{"PortSupportHelper", "#include \"support/string_util.hpp\"\n", false,
                  "src/application/ports/nested/probe.hpp"},
        GuardCase{"PortBareInternalHeader", "#include \"log.h\"\n", false, "src/application/ports/probe.h"},
        GuardCase{"PortRelativeConvenience", "#include \"../log_macros.h\"\n", false, "src/application/ports/probe.h"},
        GuardCase{"PortTraversalConvenience", "#include \"application/ports/../log_macros.h\"\n", false,
                  "src/application/ports/probe.h"},
        GuardCase{"PortDomainTraversal", "#include <domain/../support/fmt.hpp>\n", false,
                  "src/application/ports/probe.h"},
        GuardCase{"PortInternalCoro", "#include \"coro/loop.h\"\n", false, "src/application/ports/probe.h",
                  "port contracts may include only"},
        GuardCase{"PortFunctionMacro", "#define LOG_AT(level, ...) log(level, __VA_ARGS__)\n", false,
                  "src/application/ports/log.h", "must not define function-like macros"},
        GuardCase{"PortEmptyFunctionMacro", "# define HELPER() 0\n", false, "src/application/ports/nested/probe.hpp",
                  "must not define function-like macros"},
        GuardCase{"PortObjectMacrosAndComments", R"(#ifndef PROBE_H
#define PROBE_H
#define DEFAULT_VALUE (1)
// #define HELPER(x) (x)
/* #define HELPER() 0 */
// #include "application/log_macros.h"
#endif
)",
                  true, "src/application/ports/probe.h"},
        GuardCase{"ApplicationSupportStillAllowed", R"(#include "support/fmt.hpp"
#include "support/string_util.hpp"
#include "application/log_macros.h"
#include <fmt/format.h>
#include <format>
#define HELPER(x) (x)
)",
                  true, "src/application/probe.h"},
        GuardCase{"LoggingConvenienceMacroStillAllowed", "#define LOG_AT(level, ...) log(level, __VA_ARGS__)\n", true,
                  "src/application/log_macros.h"},
        GuardCase{"LegacyGlobalForward", "class NetworkInterfaces; void inspect(NetworkInterfaces&);", false,
                  "src/application/diagnostics.h", "concrete type NetworkInterfaces"},
        GuardCase{"RenamedGlobalForward", "class\n RenamedBackend\n;", false, "src/application/probe.hpp",
                  "concrete type RenamedBackend"},
        GuardCase{"GlobalStructForward", "struct BackendState;", false, "src/application/probe.cpp",
                  "concrete type BackendState"},
        GuardCase{"GlobalForwardAfterUrl", "auto u = \"https://example.org\"; class RenamedBackend;", false},
        GuardCase{"GlobalForwardWithComments", "class /* explanation */ RenamedBackend /* split */;", false},
        GuardCase{"InfrastructureType", "net::Stream* stream;", false, "src/application/probe.cpp",
                  "infrastructure namespaces"},
        GuardCase{"InfrastructureTypeAlias", "using Stream = ::net::Stream;", false},
        GuardCase{"InfrastructureTypedef", "typedef net::Stream Stream;", false},
        GuardCase{"InfrastructureNamespaceAlias", "namespace n = ::net; namespace other = n;", false},
        GuardCase{"InfrastructureNestedAlias", "namespace n = net::detail;", false},
        GuardCase{"InfrastructureImport", "using namespace ::net;", false},
        GuardCase{"InfrastructureUnqualifiedImport", "using namespace net;", false},
        GuardCase{"InfrastructureUsingType", "using net::Stream;", false},
        GuardCase{"InfrastructureForward", "namespace net { class Stream; }", false},
        GuardCase{"InfrastructureNestedForward", "namespace net::detail { struct Stream; }", false},
        GuardCase{"InfrastructureSplitQualifier", "::net\n :: Stream* stream;", false},
        GuardCase{"DnsType", "dns::Resolver* resolver;", false}, GuardCase{"HttpType", "http::Client* client;", false},
        GuardCase{"IpSourceType", "ipsource::InterfaceIpSource* source;", false},
        GuardCase{"ConfigType", "config::AppConfig* config;", false},
        GuardCase{"LoggingAlias", "namespace backend = logging;", false},
        GuardCase{"PluginType", "plugin::Loader* loader;", false},
        GuardCase{"InfrastructureRoot", "infrastructure::Backend* backend;", false},
        GuardCase{"CertificateHelper", "net::cert::load();", false},
        GuardCase{"ReasonableForwards", R"(class ApplicationHelper;
struct ApplicationState;
class BorrowedForwardOnly;
namespace domain { class InetAddress; struct RuntimeConfig; }
namespace app { class NetworkInterfacesPort; class LoggerPort; struct Services; }
namespace coro { template<class T> class Task; class CancelScope; }
namespace a = app; namespace d = domain;
using Port = a::NetworkInterfacesPort;
coro::Task<void> inspect(Port&, d::InetAddress&);
)",
                  true, "src/application/probe.h"},
        GuardCase{"ApplicationSameNameForward", "namespace app { class Stream; }", true},
        GuardCase{"DomainConfigSameNameForward", R"(namespace domain {
struct SubdomainConfig;
}
namespace app {
class IpSourcePort { public: virtual void read(const domain::SubdomainConfig&) = 0; };
}
)",
                  true, "src/application/ports/ip_source.h"},
        GuardCase{"NestedBusinessSameNameForwards", R"(namespace domain::detail { struct SubdomainConfig; }
namespace app { namespace detail { class Stream; } class RenamedBackend; }
)",
                  true},
        GuardCase{"BusinessForwardDoesNotMaskGlobal", R"(namespace domain { struct SubdomainConfig; }
namespace app { class RenamedBackend; }
class RenamedBackend;
)",
                  false, "src/application/probe.h", "concrete type RenamedBackend"},
        GuardCase{"GlobalForwardBetweenBlocks", R"(namespace app { class Stream; }
struct BackendState;
namespace domain { struct SubdomainConfig; }
)",
                  false, "src/application/probe.h", "concrete type BackendState"},
        GuardCase{"SameNameDefinitionIsNotForward", "class Stream { struct Nested {}; };", true},
        GuardCase{"InfrastructureReferenceInsideBusinessBlock", "namespace app { net::Stream* stream; }", false,
                  "src/application/probe.h", "infrastructure namespaces"},
        GuardCase{"InfrastructureGlobalImportAlias", "namespace n = ::infrastructure;", false},
        GuardCase{"CommentOnlyDefinitions", "class CommentOnlyBackend; struct AnotherCommentOnlyBackend;", true},
        GuardCase{"UnrelatedNames", "class RenamedBackendExtra; struct BackendStateView; namespace network {}", true},
        GuardCase{"InfrastructureCommentsAndStrings", R"(// namespace n = net;
/* namespace net { class Stream; } class NetworkInterfaces; */
auto note = "net::Stream; class NetworkInterfaces;";
)",
                  true},
        GuardCase{"CompositionMayUseConcreteTypes", "namespace n = net; class RenamedBackend;", true,
                  "src/composition/probe.cpp"},
        GuardCase{"PublicCancellation", "void stop(coro::Nursery& g) { g.scope().cancel(); g.cancel(); }", true},
        GuardCase{"PublicState", "bool read(coro::CancelScope& s) { return s.cancelled() || s.timed_out(); }", true},
        GuardCase{"UnrelatedRelease", "auto result = file.release(); auto other = tree.parent();", true},
        GuardCase{"PublicAlias", "namespace c = ::coro; c::Task<void> f();", true},
        GuardCase{"TransportIncludesTls", "#include \"infrastructure/network/tls/stream.h\"\n", false,
                  "src/infrastructure/network/transport/probe.cpp"},
        GuardCase{"TransportIncludesFactory", "#include \"infrastructure/network/factory/default_stream_factory.h\"\n",
                  false, "src/infrastructure/network/transport/probe.cpp"},
        GuardCase{"FactoryIncludesTls", "#include \"infrastructure/network/tls/stream.h\"\n", true,
                  "src/infrastructure/network/factory/probe.cpp"},
        GuardCase{"HttpIncludesDns", "#include \"infrastructure/dns/bootstrap/bootstrap.h\"\n", false,
                  "src/infrastructure/http/probe.cpp"},
        GuardCase{"SharedDnsIncludesResolver", "#include \"infrastructure/dns/resolver/resolver.h\"\n", false,
                  "src/infrastructure/dns/transport/exchange.cpp",
                  "shared DNS sub-layers must not depend on resolver facades"},
        GuardCase{"DnsTransportIncludesBootstrap", "#include \"infrastructure/dns/bootstrap/bootstrap.h\"\n", false,
                  "src/infrastructure/dns/transport/exchange.cpp",
                  "DNS transport sub-layer must not depend on bootstrap"},
        GuardCase{"DnsCodecIncludesCoro", "#include \"coro/task.hpp\"\n", false,
                  "src/infrastructure/dns/codec/parser.cpp",
                  "DNS endpoint and codec sub-layers must not depend on network"},
        GuardCase{"DnsCodecIncludesTransport", "#include \"infrastructure/dns/transport/exchange.h\"\n", false,
                  "src/infrastructure/dns/codec/parser.cpp",
                  "DNS endpoint and codec sub-layers must not depend on network"},
        GuardCase{"DnsFacadeIncludesResolver", "#include \"infrastructure/dns/resolver/resolver.h\"\n", true,
                  "src/infrastructure/dns/resolver/dispatcher.cpp"},
        GuardCase{
            "IpSourceSystemIncludesAsync", "#include \"infrastructure/ip_source/detail/iface.h\"\n", false,
            "src/infrastructure/ip_source/system/iface_util.cpp",
            "system IP-source helpers must not depend on application, DNS codec, async IP sources, HTTP, or coro"},
        GuardCase{"HttpIncludesResolver", "#include \"infrastructure/network/address/host_resolver.h\"\n", true,
                  "src/infrastructure/http/probe.cpp"},
        GuardCase{"CoroLoggingBackend", "#include <spdlog/spdlog.h>\n", false, "src/coro/probe.cpp",
                  "must not include a logging backend"},
        GuardCase{"SyncBridgeFutureBoundary", "#include <future>\n", true, "src/infrastructure/plugin/sync/bridge.h"},
        GuardCase{"SyncCycleCannotOwnFutures", "#include <future>\n", false, "src/infrastructure/plugin/sync/cycle.cpp",
                  "threads, futures and thread pools belong"},
        GuardCase{"AsyncPumpCannotOwnFutures", "#include <future>\n", false, "src/infrastructure/plugin/async/http.cpp",
                  "threads, futures and thread pools belong"},
        GuardCase{"InfrastructureLoggingBackend", "#include <spdlog/spdlog.h>\n", true,
                  "src/infrastructure/plugin/probe.cpp"},
        GuardCase{"InfrastructurePortStillAllowed", "#include \"application/ports/log.h\"\n", true,
                  "src/infrastructure/plugin/sync/host_services.h"},
        GuardCase{"InfrastructureLoggingConvenience", "#include \"application/log_macros.h\"\n", false,
                  "src/infrastructure/plugin/probe.cpp", "must not include the application logging convenience macros"},
        GuardCase{"InfrastructureRelativeLoggingConvenience", "#include \"../../application/log_macros.h\"\n", false,
                  "src/infrastructure/plugin/probe.cpp", "must not include the application logging convenience macros"},
        GuardCase{"InfrastructureLoggingMacroUse",
                  "void probe(const app::LoggerPort& logger, std::string_view fqdn) "
                  "{ YLOG_WARN(logger, \"cancelled for {}\", fqdn); }\n",
                  false, "src/infrastructure/plugin/probe.cpp", "must not use the application logging convenience"},
        GuardCase{"InfrastructureLoggingCommentsExempt",
                  "// YLOG_WARN(logger, \"cancelled\")\n/* YLOG_INFO(logger, \"cancelled\") */\n", true,
                  "src/infrastructure/plugin/probe.cpp"},
        GuardCase{"CoroFmtFacadeAndPosixAllowed", "#include \"support/fmt.hpp\"\n#include <poll.h>\n", true,
                  "src/coro/probe.cpp"},
        GuardCase{"Comments", "/* coro::detail::GetContext c;\n coro::Loop loop; */\n// coro::GetContext{}\n", true},
        // Regression: "//" inside a string literal is not a comment. Stripping
        // comments before string literals truncated the rest of the line and
        // silently disabled every symbol check on it, so a runtime type sitting
        // next to an endpoint literal passed the guard.
        GuardCase{"UrlLiteralDoesNotMaskRuntimeType",
                  "static constexpr const char* kHost = \"https://dns.google\"; coro::Loop loop;", false},
        GuardCase{"UrlLiteralOnItsOwnLineIsFine",
                  "static constexpr const char* kHost = \"https://dns.google/dns-query\";\n", true},
        GuardCase{"CommentedCodeAfterUrlIsStillExempt",
                  "auto u = \"https://dns.google\";\n// coro::Loop loop;\n/* coro::detail::GetContext */\n", true},
        GuardCase{"LoopHeader", "#include \"coro/loop.h\"\n", false},
        GuardCase{"ClockHeader", "#include \"coro/clock.h\"\n", false},
        GuardCase{"PromiseBaseHeader", "#include \"coro/detail/promise_base.h\"\n", false},
        GuardCase{"TaskPromiseHeader", "#include \"coro/detail/task_promise.hpp\"\n", false},
        GuardCase{"NurseryStateHeader", "#include \"coro/detail/nursery_state.hpp\"\n", false},
        GuardCase{"RetiredTaskGroupHeader", "#include \"coro/task_group.hpp\"\n", false},
        GuardCase{"RetiredGroupHeader", "#include \"coro/group.hpp\"\n", false},
        GuardCase{"FdHeader", "#include \"coro/fd_wait.hpp\"\n", false},
        GuardCase{"ResultBoxHeader", "#include \"coro/detail/result_box.hpp\"\n", false},
        GuardCase{"WaitOperationHeader", "#include \"coro/detail/wait_operation.hpp\"\n", false},
        GuardCase{"TimerNodeHeader", "#include \"coro/detail/timer_node.h\"\n", false},
        GuardCase{"PluginDetailHeader", "#include \"coro/detail/access.h\"\n", false,
                  "src/infrastructure/plugin/probe.cpp", "coro detail headers are runtime-private"},
        GuardCase{"PluginDetailSymbol", "coro::detail::WaitOperation* node = nullptr;\n", false,
                  "src/infrastructure/plugin/probe.cpp", "coro detail types are runtime-private"},
        GuardCase{"PluginHostHeader", "#include \"coro/host.h\"\n", true, "src/infrastructure/plugin/probe.cpp"},
        GuardCase{"ApplicationHostHeader", "#include \"coro/host.h\"\n", false, "src/application/probe.cpp",
                  "application may include only public coro headers"},
        GuardCase{"RunHeader", "#include \"coro/run.hpp\"\n", false},
        GuardCase{"UmbrellaHeader", "#include \"coro/coro.h\"\n", false},
        GuardCase{"Context", "auto c = co_await coro::GetContext{};", false},
        GuardCase{"InternalContext", "auto c = co_await coro::detail::GetContext{};", false},
        GuardCase{"LoopObject", "coro::Loop loop;", false}, GuardCase{"ClockObject", "coro::ManualClock clock;", false},
        GuardCase{"FrameType", "coro::PromiseBase* frame;", false},
        GuardCase{"WaitType", "coro::WaitOperation node;", false},
        GuardCase{"ExecutionRecord", "coro::ExecutionRecord record;", false},
        GuardCase{"ResultState", "coro::ResultState<int> result;", false},
        GuardCase{"ChildEntry", "coro::ChildEntry<int>* entry;", false},
        GuardCase{"NurseryState", "coro::NurseryState* state;", false},
        GuardCase{"CancelSubscription", "coro::CancelSubscription* subscription;", false},
        GuardCase{"Alias", "namespace c = coro; auto c = co_await c::detail::GetContext{};", false},
        GuardCase{"AliasChain", "namespace c = ::coro; namespace d = c; d::Loop loop;", false},
        GuardCase{"UsingType", "using coro::Loop; Loop loop;", false},
        GuardCase{"UsingNamespace", "using namespace coro; Loop loop;", false},
        GuardCase{"GlobalUsingNamespace", "using namespace ::coro; Loop loop;", false},
        GuardCase{"InternalAlias", "namespace d = coro::detail;", false},
        GuardCase{"SplitQualifier", "auto c = co_await coro\n :: detail\n :: GetContext{};", false},
        GuardCase{"DeducedWaiter", "scope.remove_subscriber(node);", false},
        GuardCase{"CallbackAddress", "auto action = &coro::CancelScope::timeout_action;", false},
        GuardCase{"TaskContext", "task.bind_context(loop, scope);", false},
        GuardCase{"PromiseAlias", "using P = coro::Task<void>::promise_type;", false},
        GuardCase{"ThirdPartyReflection", "#include <magic_enum/magic_enum.hpp>\n", false},
        GuardCase{"PluginSdkFacadeAllowed", "#include <yaddnsc/sdk/driver.hpp>\n#include <yaddnsc/sdk/format.hpp>\n",
                  true, "driver/probe.cpp"},
        GuardCase{"PluginUtilBypass", "#include <yaddnsc/util/format.hpp>\n", false, "driver/probe.cpp",
                  "host src/ module headers"},
        GuardCase{"PluginIncludesDaemon", "#include \"composition/daemon/run.h\"\n", false, "driver/probe.cpp",
                  "host src/ module headers"},
        GuardCase{"CompositionIncludesCliCommand", "#include \"cli/command.h\"\n", false, "src/composition/probe.cpp",
                  "command-line parsing belongs to the CLI entry"},
        GuardCase{"ApplicationIncludesCliParser", "#include \"cli/parser.h\"\n", false, "src/application/probe.cpp",
                  "command-line parsing belongs to the CLI entry"},
        GuardCase{"ApplicationIncludesDaemon", "#include \"composition/daemon/run.h\"\n", false,
                  "src/application/probe.cpp", "application may include only public coro headers"},
        GuardCase{"DiagnosticsIncludesCliPresenter", "#include \"cli/presenter.h\"\n", true,
                  "src/composition/diagnostics/probe.cpp"},
        GuardCase{"DiagnosticsIncludesDaemon", "#include \"composition/daemon/run.h\"\n", false,
                  "src/composition/diagnostics/probe.cpp", "one-shot diagnostics must not include daemon"},
        GuardCase{"SharedCompositionIncludesCli", "#include \"cli/presenter.h\"\n", false,
                  "src/composition/shared/probe.cpp", "shared composition must not include CLI"},
        GuardCase{"SharedCompositionIncludesDiagnostics", "#include \"composition/diagnostics/runner.h\"\n", false,
                  "src/composition/shared/probe.cpp", "shared composition must not include CLI"},
        GuardCase{"SharedCompositionIncludesDaemon", "#include \"composition/daemon/run.h\"\n", false,
                  "src/composition/shared/probe.cpp", "shared composition must not include CLI"},
        GuardCase{"DaemonIncludesCliCommand", "#include \"cli/command.h\"\n", false, "src/composition/daemon/probe.cpp",
                  "command-line parsing belongs to the CLI entry"},
        GuardCase{"DaemonIncludesCliPresenter", "#include \"cli/presenter.h\"\n", false,
                  "src/composition/daemon/probe.cpp", "the daemon mode must not include CLI"},
        GuardCase{"DaemonIncludesDiagnostics", "#include \"composition/diagnostics/runner.h\"\n", false,
                  "src/composition/daemon/probe.cpp", "the daemon mode must not include CLI"},
        GuardCase{"DaemonIncludesThread", "#include <thread>\n", false, "src/composition/daemon/probe.cpp",
                  "threads, futures and thread pools belong to the coroutine runtime"},
        GuardCase{"DaemonIncludesCoroDetail", "#include \"coro/detail/pipe.h\"\n", false,
                  "src/composition/daemon/probe.cpp", "coro detail headers are runtime-private"},
        GuardCase{"DaemonStartupIncludesCoro", "#include \"coro/task.hpp\"\n", false,
                  "src/composition/daemon/startup.cpp",
                  "daemon synchronous startup must not include coroutine runtime"},
        GuardCase{"DaemonStartupIncludesTracedLoop", "#include \"composition/shared/traced_loop.h\"\n", false,
                  "src/composition/daemon/startup.cpp",
                  "daemon synchronous startup must not include coroutine runtime"},
        GuardCase{"DaemonStartupIncludesGatewayHost", "#include \"composition/shared/gateway_host.hpp\"\n", false,
                  "src/composition/daemon/startup.cpp",
                  "daemon synchronous startup must not include coroutine runtime"},
        GuardCase{"DaemonStartupIncludesRuntimeAssemblyAllowed", "#include \"composition/shared/runtime_assembly.h\"\n",
                  true, "src/composition/daemon/startup.cpp"},
        GuardCase{"CliIncludesComposition", "#include \"composition/diagnostics/runner.h\"\n", false,
                  "src/cli/probe.cpp", "must not include execution entry points"},
        GuardCase{"CliIncludesDaemon", "#include \"composition/daemon/run.h\"\n", false, "src/cli/probe.cpp",
                  "must not include execution entry points"},
        GuardCase{"CliIncludesDaemonAnyHeader", "#include \"composition/daemon/anything.h\"\n", false,
                  "src/cli/probe.cpp", "must not include execution entry points"},
        // The CLI formats what the composition root parsed; it reaches no
        // infrastructure module itself.
        GuardCase{"CliIncludesInfrastructure", "#include \"infrastructure/dns/endpoint/endpoint.h\"\n", false,
                  "src/cli/probe.cpp", "must not include infrastructure/"},
        GuardCase{"CliIncludesInfrastructureAngle", "#include <infrastructure/config/detail/config.h>\n", false,
                  "src/cli/probe.cpp", "must not include infrastructure/"},
        GuardCase{"CliIncludesDomain", "#include \"domain/config/dns_config.h\"\n", true, "src/cli/probe.cpp"},
        // The plugin host is handed its settings; it does not read the
        // configuration module.
        GuardCase{"PluginIncludesConfig", "#include \"infrastructure/config/detail/config.h\"\n", false,
                  "src/infrastructure/plugin/probe.cpp", "must not include the configuration module"},
        GuardCase{"PluginIncludesConfigAngle", "#include <infrastructure/config/detail/redaction.h>\n", false,
                  "src/infrastructure/plugin/probe.cpp", "must not include the configuration module"},
        GuardCase{"PluginIncludesInfrastructureAllowed", "#include \"infrastructure/plugin/driver_catalog.h\"\n", true,
                  "src/infrastructure/plugin/probe.cpp"},
        GuardCase{"QuotedPublicUtilInclude", "#include \"yaddnsc/util/format.hpp\"\n", false,
                  "src/infrastructure/http/probe.cpp", "must use angle brackets"},
        GuardCase{"AnglePublicUtilInclude", "#include <yaddnsc/util/format.hpp>\n", true,
                  "src/infrastructure/http/probe.cpp"},
        GuardCase{"QuotedPublicSdkInclude", "#include \"yaddnsc/sdk/driver_abi.h\"\n", false, "test/unit/probe.cpp",
                  "must use angle brackets"},
        // Linux/GNU-only POSIX extensions are confined to designated platform
        // adapters so Darwin/macOS builds do not break in CI.
        GuardCase{"TestUsesSockNonblock", "int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);\n", false,
                  "test/component/probe.cpp", "Linux/GNU-only POSIX extension"},
        GuardCase{"TestUsesAccept4", "int c = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);\n", false,
                  "test/component/probe.cpp", "Linux/GNU-only POSIX extension"},
        GuardCase{"SrcUsesMsgNosignal", "int flags = MSG_NOSIGNAL;\n", false, "src/infrastructure/http/probe.cpp",
                  "Linux/GNU-only POSIX extension"},
        GuardCase{"SrcIncludesLinuxEpoll", "#include <sys/epoll.h>\n", false, "src/infrastructure/network/probe.cpp",
                  "Linux-only header"},
        GuardCase{"SanctionedSocketOpsAllowed", "#ifdef SOCK_CLOEXEC\nint f = SOCK_CLOEXEC;\n#endif\n", true,
                  "src/infrastructure/network/transport/socket_ops.cpp"},
        GuardCase{"PortableFcntlAllowed",
                  "int fd = ::socket(AF_INET, SOCK_STREAM, 0);\n::fcntl(fd, F_SETFD, FD_CLOEXEC);\n", true,
                  "test/component/probe.cpp"}),
    [](const ::testing::TestParamInfo<GuardCase>& case_info) { return case_info.param.name; });

// A normative rule states a discipline and links the owner document. Naming a
// project path or symbol forces an edit on every rename, so the fact belongs in
// an owner document under docs/.
struct RulesCase {
    const char* id;    // unique, identifier-safe
    const char* file;  // which normative rules file it lands in
    const char* source;
    bool allowed;
};

class RulesFactGuard : public ::testing::TestWithParam<RulesCase> {};

TEST_P(RulesFactGuard, Check_RuleStatesPrincipleNotProjectFact) {
    const RulesCase& test = GetParam();
    ComponentTest::TempDirectory dir{(std::filesystem::temp_directory_path() / "yaddnsc-rules-guard-XXXXXX").string()};
    std::filesystem::create_directories(dir.path() / "rules");
    std::filesystem::create_directories(dir.path() / "src/application");
    std::filesystem::create_directories(dir.path() / "include/yaddnsc/sdk");
    // The SDK header must exist before the C-ABI rule can run.
    std::ofstream(dir.path() / "include/yaddnsc/sdk/driver_abi.h") << "#include <stdint.h>\n";
    std::ofstream(dir.path() / "src/application/probe.cpp") << "\n";
    std::ofstream(dir.path() / "rules" / test.file) << test.source;
    const auto output = dir.path() / "output.txt";
    const std::string root_argument = "-DPROJECT_SOURCE_DIR=" + dir.path().string();

    const pid_t pid = ::fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
        if (!redirect_stdout_and_stderr_to(output.c_str())) {
            ::_exit(126);
        }
        ::execl(YADDNSC_TEST_CMAKE, YADDNSC_TEST_CMAKE, root_argument.c_str(), "-P", YADDNSC_TEST_GUARD, nullptr);
        ::_exit(127);
    }
    int status = 0;
    pid_t waited;
    do {
        waited = ::waitpid(pid, &status, 0);
    } while (waited == -1 && errno == EINTR);
    ASSERT_EQ(waited, pid);
    ASSERT_TRUE(WIFEXITED(status));
    const int exit_code = WEXITSTATUS(status);
    ASSERT_NE(exit_code, 126);
    ASSERT_NE(exit_code, 127);
    std::ifstream stream{output};
    const std::string diagnostic{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
    EXPECT_EQ(exit_code == 0, test.allowed) << diagnostic;
    if (!test.allowed) {
        EXPECT_NE(diagnostic.find("rules/"), std::string::npos) << diagnostic;
    }
}

INSTANTIATE_TEST_SUITE_P(
    RulesFacts, RulesFactGuard,
    ::testing::Values(
        RulesCase{"PublicUtilPath", "02-implementation.md", "Reuse utilities from `include/yaddnsc/util/`.\n", false},
        RulesCase{"QualifiedSymbol", "02-implementation.md", "Await `coro::Task` from the application layer.\n", false},
        RulesCase{"LoggingMacro", "03-error-handling.md", "Log through the `YLOG_INFO` macro.\n", false},
        RulesCase{"BudgetConstant", "04-quality-and-process.md", "One cycle is bounded by `UPDATE_BUDGET`.\n", false},
        RulesCase{"SourcePath", "04-quality-and-process.md", "See `src/application/services.h`.\n", false},
        RulesCase{"BootstrapName", "01-language-and-build.md", "Use the CPM.cmake setup in `cmake/`.\n", false},
        RulesCase{"OwnerDocLink", "02-implementation.md", "See [Layers](../docs/architecture.md#layers).\n", true},
        RulesCase{"SlashProse", "04-quality-and-process.md", "Build/test/CI details belong in `docs/development.md`.\n",
                  true},
        RulesCase{"PlainPrinciple", "01-language-and-build.md",
                  "State the principle and link the owner document instead.\n", true},
        RulesCase{"GenericPrinciple", "03-error-handling.md", "A deadline wraps the operation; see Architecture.\n",
                  true},
        RulesCase{"ExamplesExempt", "05-examples.md",
                  "See `src/infrastructure/dns/resolver/resolver.h` for the contract.\n", true}),
    [](const ::testing::TestParamInfo<RulesCase>& case_info) { return case_info.param.id; });

}  // namespace
