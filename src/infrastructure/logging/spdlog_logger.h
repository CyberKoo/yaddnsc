#ifndef YADDNSC_INFRASTRUCTURE_LOGGING_SPDLOG_LOGGER_H
#define YADDNSC_INFRASTRUCTURE_LOGGING_SPDLOG_LOGGER_H

#include <source_location>
#include <string_view>

#include "application/ports/log.h"
#include "infrastructure/logging/external_logger.h"

namespace logging {

/// SpdlogLogger — central spdlog adapter implementing both app::LoggerPort and
/// logging::ExternalLogger over the process-wide default logger.
///
/// Forwards source locations to spdlog::source_loc so log patterns using
/// `%s` / `%#` stay meaningful. External (plugin) location strings are interned
/// into a bounded process-lifetime pool after checking level enablement.
///
/// Thread safety: concurrent log calls are safe; reads take an atomic shared
/// snapshot of `spdlog::default_logger()`.
class SpdlogLogger final : public app::LoggerPort, public ExternalLogger {
public:
    [[nodiscard]] bool is_enabled(app::LogLevel level) const override;

    void log(app::LogLevel level, std::string_view message, const std::source_location& loc) const override;

    void log_external(app::LogLevel level, std::string_view message, std::string_view file, int line,
                      std::string_view function) const override;
};

}  // namespace logging

#endif  // YADDNSC_INFRASTRUCTURE_LOGGING_SPDLOG_LOGGER_H
