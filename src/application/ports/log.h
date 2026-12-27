#ifndef YADDNSC_APPLICATION_PORTS_LOG_H
#define YADDNSC_APPLICATION_PORTS_LOG_H

#include <source_location>
#include <string_view>

#include "application/ports/log_level.h"  // IWYU pragma: export

namespace app {

/// LoggerPort — thin, thread-safe log facade port for the application layer.
///
/// Every record carries a source location (file / line / function);
/// implementations forward it to the logging backend (spdlog::source_loc for
/// logging::SpdlogLogger), keeping the `%s` / `%#` pattern fields meaningful.
///
/// Application call sites may use the formatting facade in application/log_macros.h.
/// Adapters consume this contract directly without a formatting dependency.
class LoggerPort {
public:
    virtual ~LoggerPort() = default;

    LoggerPort(const LoggerPort&) = delete;
    LoggerPort& operator=(const LoggerPort&) = delete;

    /// Whether `level` would be emitted — allows callers to skip unnecessary work.
    [[nodiscard]] virtual bool is_enabled(LogLevel level) const = 0;

    /// Emit one already-formatted record.
    /// @note Implementations must be thread-safe.
    virtual void log(LogLevel level, std::string_view message, const std::source_location& loc) const = 0;

protected:
    LoggerPort() = default;
    LoggerPort(LoggerPort&&) noexcept = default;
    LoggerPort& operator=(LoggerPort&&) noexcept = default;
};

}  // namespace app


#endif  // YADDNSC_APPLICATION_PORTS_LOG_H
