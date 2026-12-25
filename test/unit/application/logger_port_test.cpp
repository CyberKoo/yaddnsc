//
// LoggerPort and YLOG_* macro behaviour: enabled levels format and forward
// source locations; disabled levels do not evaluate message arguments.
//

#include <source_location>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "application/log_macros.h"
#include "application/ports/log.h"
#include "mocks/null_logger.h"
#include "mocks/recording_logger.h"

TEST(LoggerPortTest, Ylog_Enabled_FormatsMessage) {
    RecordingLogger logger;
    const auto call_line = std::source_location::current().line() + 1;
    YLOG_WARN(logger, "formatted {}", 42);
    ASSERT_EQ(logger.records().size(), 1u);
    EXPECT_EQ(logger.records()[0].level, app::LogLevel::WARN);
    EXPECT_EQ(logger.records()[0].message, "formatted 42");
    EXPECT_EQ(logger.records()[0].file, std::source_location::current().file_name());
    EXPECT_EQ(logger.records()[0].line, static_cast<int>(call_line));
}

TEST(LoggerPortTest, Ylog_Disabled_DoesNotEvaluateMessageArguments) {
    NullLogger logger;
    bool argument_evaluated = false;

    YLOG_WARN(logger, "formatted {}", (argument_evaluated = true, 42));
    EXPECT_FALSE(argument_evaluated);
}
