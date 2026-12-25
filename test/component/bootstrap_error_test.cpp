#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>
#include <sys/stat.h>
#include <unistd.h>

#include "application/requests.h"
#include "composition/daemon/run.h"
#include "composition/diagnostics/runner.h"
#include "fixtures/cli_test_support.hpp"
#include "fixtures/sample_config.h"
#include "infrastructure/logging/async_logging.h"
#include "mocks/allocation_fault.h"

namespace {

#ifdef YADDNSC_TEST_WRAP_SIGACTION
int failing_signal = 0;
#endif

struct LoggerGuard {
    std::shared_ptr<spdlog::logger> previous{spdlog::default_logger()};

    ~LoggerGuard() {
        test::set_allocation_fault_hook(nullptr);
#ifdef YADDNSC_TEST_WRAP_SIGACTION
        failing_signal = 0;
#endif
        logging::shutdown();
        spdlog::set_default_logger(previous);
    }
};

class CollectingSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> messages;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        messages.emplace_back(msg.payload.data(), msg.payload.size());
    }

    void flush_() override {}
};

[[nodiscard]] bool contains(const std::shared_ptr<CollectingSink>& sink, const std::string& needle) {
    return std::any_of(sink->messages.begin(), sink->messages.end(),
                       [&](const std::string& message) { return message.find(needle) != std::string::npos; });
}

struct ShutdownProbe {
    off_t stderr_size{-1};
};

class ShutdownProbeSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    explicit ShutdownProbeSink(std::shared_ptr<ShutdownProbe> probe) : probe_(std::move(probe)) {}

    ~ShutdownProbeSink() override {
        struct stat status{};
        if (::fstat(STDERR_FILENO, &status) == 0) {
            probe_->stderr_size = status.st_size;
        }
    }

protected:
    void sink_it_(const spdlog::details::log_msg&) override {}

    void flush_() override {}

private:
    std::shared_ptr<ShutdownProbe> probe_;
};

void fail_next_allocation(std::size_t) {
    test::set_allocation_fault_hook(nullptr);
    throw std::bad_alloc{};
}

#ifdef YADDNSC_TEST_WRAP_SIGACTION
// NOLINTNEXTLINE(bugprone-reserved-identifier)  // ld --wrap requires this exact symbol name
extern "C" int __real_sigaction(int signal, const struct sigaction* action, struct sigaction* previous) noexcept;

// NOLINTNEXTLINE(bugprone-reserved-identifier)  // ld --wrap requires this exact symbol name
extern "C" int __wrap_sigaction(int signal, const struct sigaction* action, struct sigaction* previous) noexcept {
    if (action != nullptr && signal == failing_signal) {
        failing_signal = 0;
        errno = EIO;
        return -1;
    }
    return __real_sigaction(signal, action, previous);
}
#endif

}  // namespace

TEST(BootstrapError, DiagnosticErrorIsPresentedBeforeLoggingShutdown) {
    const LoggerGuard guard;
    const auto probe = std::make_shared<ShutdownProbe>();
    {
        auto sink = std::make_shared<ShutdownProbeSink>(probe);
        spdlog::set_default_logger(std::make_shared<spdlog::logger>("", sink));
        sink.reset();
    }

    const CliTestSupport::TempConfigFile config{std::string(Fixtures::INVALID_JSON)};
    CliTestSupport::StreamCapture error{STDERR_FILENO};
    EXPECT_EQ(Composition::run_diagnostic(app::ConfigShowRequest{config.path()}), EXIT_FAILURE);

    ASSERT_NE(probe->stderr_size, -1);
    EXPECT_GT(probe->stderr_size, 0);
    EXPECT_NE(error.str().find("Error: "), std::string::npos);
}

TEST(BootstrapError, LoggingInitializationFailureUsesCriticalBeforeShutdown) {
    const LoggerGuard guard;
    const auto sink = std::make_shared<CollectingSink>();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("", sink));
    CliTestSupport::StreamCapture error{STDERR_FILENO};

    test::set_allocation_fault_hook(fail_next_allocation);
    EXPECT_EQ(Composition::run_diagnostic(app::InfoRequest{}), EXIT_FAILURE);
    test::set_allocation_fault_hook(nullptr);

    EXPECT_TRUE(contains(sink, "Unhandled exception. Error:"));
    EXPECT_EQ(error.str(), "");
}

#ifdef YADDNSC_TEST_WRAP_SIGACTION
TEST(BootstrapError, StopSignalInstallationFailureStillShutsDownLogging) {
    const LoggerGuard guard;
    const auto sink = std::make_shared<CollectingSink>();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("", sink));
    const auto* before = spdlog::default_logger().get();

    failing_signal = SIGINT;
    EXPECT_EQ(Daemon::run(app::DaemonRequest{"unused"}), EXIT_FAILURE);
    failing_signal = 0;

    EXPECT_TRUE(contains(sink, "Unhandled exception. Error:"));
    const auto after = spdlog::default_logger();
    ASSERT_NE(after, nullptr);
    EXPECT_NE(after.get(), before);
    EXPECT_EQ(after->name(), "tail");
}
#endif
