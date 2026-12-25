//
// Unit tests for the asynchronous logging pipeline
// (src/infrastructure/logging/async_logging.cpp).
//
// The test installs its own recording sink as the default logger, brings up the
// async pipeline over it, emits through both the app::LoggerPort facade and a direct
// SPDLOG_* macro, checks the overrun counter is readable, drains the pipeline,
// and only then asserts — the sink is written by the drain thread, so reading it
// before shutdown would race.
// =============================================================================

#include "infrastructure/logging/async_logging.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <spdlog/async.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "application/ports/log.h"
#include "infrastructure/logging/spdlog_logger.h"

namespace {


/// spdlog sink that records every payload it receives.
class CollectingSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> messages;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        messages.emplace_back(msg.payload.data(), msg.payload.size());
    }

    void flush_() override {}
};

/// Recording sink whose writes wait on a gate, so the drain thread can be held
/// while the queue is flooded.
class GatedSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> messages;
    std::atomic<bool> entered{false};
    std::atomic<bool> released{false};

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        entered.store(true, std::memory_order_release);
        entered.notify_all();
        released.wait(false, std::memory_order_acquire);
        messages.emplace_back(msg.payload.data(), msg.payload.size());
    }

    void flush_() override {}
};

[[nodiscard]] bool contains(const std::shared_ptr<CollectingSink>& sink, const std::string& needle) {
    return std::find(sink->messages.begin(), sink->messages.end(), needle) != sink->messages.end();
}

}  // namespace

TEST(AsyncLogging, FacadeAndSpdlogMacroShareTheAsyncPipeline) {
    // A synchronous default logger over our sink is the starting point; the
    // pipeline adopts its sinks, level and pattern.
    auto sink = std::make_shared<CollectingSink>();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("", sink));

    logging::initialize();

    // The overrun counter is readable and starts clean. The handle is scoped so
    // it does not outlive shutdown(): keeping a pool reference would stop
    // spdlog::shutdown() from destroying (and therefore draining) it.
    {
        const auto pool = spdlog::thread_pool();
        ASSERT_NE(pool, nullptr);
        EXPECT_EQ(pool->overrun_counter(), 0u);
    }

    SPDLOG_INFO("direct-spdlog-message");
    const logging::SpdlogLogger facade;
    facade.log(app::LogLevel::INFO, "facade-message", std::source_location::current());

    // Drains the queue and joins the drain thread, so the sink is stable.
    logging::shutdown();

    EXPECT_TRUE(contains(sink, "direct-spdlog-message"));
    EXPECT_TRUE(contains(sink, "facade-message"));

    // Restore a synchronous default logger: the pipeline is gone, and a later
    // case in this binary must not log into a torn-down pool.
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("", sink));
}

TEST(AsyncLogging, Overflow_IsCountedAndReportedAtShutdown) {
    auto sink = std::make_shared<GatedSink>();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("", sink));

    logging::initialize();

    struct PipelineGuard {
        std::shared_ptr<GatedSink> sink;
        bool drained = false;

        void drain() noexcept {
            if (!drained) {
                sink->released.store(true, std::memory_order_release);
                sink->released.notify_all();
                logging::shutdown();
                drained = true;
            }
        }

        ~PipelineGuard() { drain(); }
    } pipeline{sink};

    // Park the drain thread on the first write, then flood past the queue
    // capacity (8192): the excess must be dropped — counted on the discard
    // counter under discard_new, on the overrun counter under the overrun_oldest
    // fallback (spdlog < 1.15).
    SPDLOG_INFO("hold-the-drain-thread");
    sink->entered.wait(false, std::memory_order_acquire);
    constexpr std::size_t flood = 8192 + 200;
    for (std::size_t i = 0; i < flood; ++i) {
        SPDLOG_INFO("flood-{}", i);
    }

    std::size_t dropped = 0;
    {
        const auto pool = spdlog::thread_pool();
        ASSERT_NE(pool, nullptr);
#if SPDLOG_VERSION >= 11500
        dropped = pool->discard_counter();
#else
        dropped = pool->overrun_counter();
#endif
    }
    EXPECT_GT(dropped, 0u);

    pipeline.drain();

    // The drop must be visible: shutdown reports the discarded count at WARN.
    const auto reported = std::any_of(sink->messages.begin(), sink->messages.end(), [](const std::string& message) {
        return message.find("Log queue overflowed:") != std::string::npos;
    });
    EXPECT_TRUE(reported);

    spdlog::set_default_logger(std::make_shared<spdlog::logger>("", sink));
}

TEST(AsyncLogging, DefaultStdoutConsoleSinkIsReplacedWithStderr) {
    auto stdout_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("", std::move(stdout_sink)));

    logging::initialize();

    const auto logger = spdlog::default_logger();
    ASSERT_NE(logger, nullptr);
    ASSERT_EQ(logger->sinks().size(), 1u);
    EXPECT_EQ(std::dynamic_pointer_cast<spdlog::sinks::stdout_color_sink_mt>(logger->sinks().front()), nullptr);
    EXPECT_NE(std::dynamic_pointer_cast<spdlog::sinks::stderr_color_sink_mt>(logger->sinks().front()), nullptr);

    logging::shutdown();

    auto sink = std::make_shared<CollectingSink>();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("", std::move(sink)));
}
