//
// Unit tests for SpdlogLogger (src/infrastructure/logging/spdlog_logger.cpp).
//
// The app::LogLevel → spdlog::level mapping (to_spdlog_level) is exercised for
// every severity through a recording spdlog sink installed as the default
// logger. Both the source_location overload (log) and the plain-data overload
// (log_explicit, used by plugin Host Services) are checked, plus is_enabled()
// gating against the active spdlog level.
// =============================================================================

#include "infrastructure/logging/spdlog_logger.h"

#include <array>
#include <memory>
#include <mutex>
#include <source_location>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include "application/ports/log.h"
#include "infrastructure/logging/level_mapping.h"

namespace {

struct RecordedRecord {
    spdlog::level::level_enum level;
    std::string message;
    std::string file;
    int line;
    std::string function;
};

/// spdlog sink that records every record it receives.
class RecordingSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<RecordedRecord> records;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        records.push_back(
            RecordedRecord{msg.level, std::string(msg.payload.data(), msg.payload.size()),
                           msg.source.filename != nullptr ? std::string(msg.source.filename) : std::string{},
                           static_cast<int>(msg.source.line),
                           msg.source.funcname != nullptr ? std::string(msg.source.funcname) : std::string{}});
    }

    void flush_() override {}
};

/// Swap a recording logger in as the spdlog default; restore the previous one
/// on scope exit. Logging is synchronous, so after log() returns the records
/// are stable to read.
class ScopedRecordingLogger {
public:
    ScopedRecordingLogger() : original_(spdlog::default_logger()) {
        auto sink = std::make_shared<RecordingSink>();
        sink_ = sink;
        auto logger = std::make_shared<spdlog::logger>("yaddnsc_spdlog_logger_test", std::move(sink));
        logger->set_level(spdlog::level::trace);
        spdlog::set_default_logger(logger);
    }

    ~ScopedRecordingLogger() { spdlog::set_default_logger(original_); }

    ScopedRecordingLogger(const ScopedRecordingLogger&) = delete;
    ScopedRecordingLogger& operator=(const ScopedRecordingLogger&) = delete;

    [[nodiscard]] const std::vector<RecordedRecord>& records() const { return sink_->records; }

private:
    std::shared_ptr<spdlog::logger> original_;
    std::shared_ptr<RecordingSink> sink_;
};

}  // namespace

TEST(SpdlogLoggerTest, ForwardsEveryLevelWithSourceLocation) {
    ScopedRecordingLogger env;
    const logging::SpdlogLogger logger;

    logger.log(app::LogLevel::TRACE, "t", std::source_location::current());
    logger.log(app::LogLevel::DEBUG, "d", std::source_location::current());
    logger.log(app::LogLevel::INFO, "i", std::source_location::current());
    logger.log(app::LogLevel::WARN, "w", std::source_location::current());
    logger.log(app::LogLevel::ERROR, "e", std::source_location::current());
    logger.log(app::LogLevel::CRITICAL, "c", std::source_location::current());

    const auto& records = env.records();
    ASSERT_EQ(records.size(), 6u);
    EXPECT_EQ(records[0].level, spdlog::level::trace);
    EXPECT_EQ(records[1].level, spdlog::level::debug);
    EXPECT_EQ(records[2].level, spdlog::level::info);
    EXPECT_EQ(records[3].level, spdlog::level::warn);
    EXPECT_EQ(records[4].level, spdlog::level::err);
    EXPECT_EQ(records[5].level, spdlog::level::critical);
    for (const auto& record : records) {
        EXPECT_EQ(record.message.size(), 1u);  // single-char payload survives intact
        EXPECT_FALSE(record.file.empty());     // source location forwarded
    }
}

TEST(SpdlogLoggerTest, LogExternalForwardsExplicitSourceLocation) {
    ScopedRecordingLogger env;
    const logging::SpdlogLogger logger;

    // The plugin Host Services path: location arrives as plain data.
    logger.log_external(app::LogLevel::WARN, "via external", "plugin.cpp", 42, "update");

    const auto& records = env.records();
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records[0].level, spdlog::level::warn);
    EXPECT_EQ(records[0].message, "via external");
    EXPECT_EQ(records[0].file, "plugin.cpp");
    EXPECT_EQ(records[0].line, 42);
    EXPECT_EQ(records[0].function, "update");
}

TEST(SpdlogLoggerTest, LogExternalHandlesEmptyAndOverlongLocationsSafely) {
    ScopedRecordingLogger env;
    const logging::SpdlogLogger logger;

    logger.log_external(app::LogLevel::INFO, "no-loc", {}, 99, {});
    const std::string huge_file(512, 'x');
    logger.log_external(app::LogLevel::INFO, "overlong", huge_file, 17, huge_file);

    const auto& records = env.records();
    ASSERT_EQ(records.size(), 2u);
    EXPECT_TRUE(records[0].file.empty());
    EXPECT_EQ(records[0].line, 0);
    EXPECT_TRUE(records[0].function.empty());
    EXPECT_EQ(records[1].file, "<plugin>");
    EXPECT_EQ(records[1].line, 17);
    EXPECT_TRUE(records[1].function.empty());
}

TEST(SpdlogLoggerTest, IsEnabledFollowsTheActiveSpdlogLevel) {
    ScopedRecordingLogger env;
    spdlog::default_logger()->set_level(spdlog::level::info);
    const logging::SpdlogLogger logger;

    EXPECT_FALSE(logger.is_enabled(app::LogLevel::TRACE));
    EXPECT_FALSE(logger.is_enabled(app::LogLevel::DEBUG));
    EXPECT_TRUE(logger.is_enabled(app::LogLevel::INFO));
    EXPECT_TRUE(logger.is_enabled(app::LogLevel::WARN));
    EXPECT_TRUE(logger.is_enabled(app::LogLevel::ERROR));
    EXPECT_TRUE(logger.is_enabled(app::LogLevel::CRITICAL));
}

TEST(SpdlogLoggerTest, ToSpdlogLevelMapsEveryApplicationSeverity) {
    const std::array<std::pair<app::LogLevel, spdlog::level::level_enum>, 6> cases{{
        {app::LogLevel::TRACE, spdlog::level::trace},
        {app::LogLevel::DEBUG, spdlog::level::debug},
        {app::LogLevel::INFO, spdlog::level::info},
        {app::LogLevel::WARN, spdlog::level::warn},
        {app::LogLevel::ERROR, spdlog::level::err},
        {app::LogLevel::CRITICAL, spdlog::level::critical},
    }};

    for (const auto& [input, expected] : cases) {
        EXPECT_EQ(logging::to_spdlog_level(input), expected);
    }
    EXPECT_EQ(logging::to_spdlog_level(static_cast<app::LogLevel>(99)), spdlog::level::info);
}
