//
// NullLogger — app::LoggerPort test double that drops every record.
//
// is_enabled() is always false, so the YLOG_* macros skip message
// formatting entirely (same fast path as a disabled spdlog level).
// =============================================================================

#ifndef YADDNSC_TEST_MOCKS_NULL_LOGGER_H
#define YADDNSC_TEST_MOCKS_NULL_LOGGER_H

#include <source_location>
#include <string_view>

#include "application/ports/log.h"
#include "infrastructure/logging/external_logger.h"

class NullLogger final : public app::LoggerPort, public logging::ExternalLogger {
public:
    [[nodiscard]] bool is_enabled(app::LogLevel) const override { return false; }

    void log(app::LogLevel, std::string_view, const std::source_location&) const override {}

    void log_external(app::LogLevel, std::string_view, std::string_view, int, std::string_view) const override {}
};

#endif  // YADDNSC_TEST_MOCKS_NULL_LOGGER_H
