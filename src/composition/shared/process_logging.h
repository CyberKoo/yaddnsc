#ifndef YADDNSC_COMPOSITION_SHARED_PROCESS_LOGGING_H
#define YADDNSC_COMPOSITION_SHARED_PROCESS_LOGGING_H

#include <exception>
#include <optional>

#include "application/ports/log_level.h"
#include "infrastructure/logging/async_logging.h"
#include "infrastructure/logging/level_scope.h"
#include "infrastructure/logging/spdlog_logger.h"

namespace composition::detail {

/// RAII owner of the process-wide asynchronous logging session and its
/// verbosity override. When paired with coro::StopSignals, construct after it
/// so signal handling covers log drain and previous dispositions are restored
/// only after the drain thread joins. Destruction restores the level and drains
/// queued records before shutting down the logging pipeline.
class ProcessLogging {
public:
    explicit ProcessLogging(std::optional<app::LogLevel> requested);

    /// Construct a logging session with all emission suppressed (`off`).
    [[nodiscard]] static ProcessLogging silent();

    ~ProcessLogging() noexcept;

    ProcessLogging(const ProcessLogging&) = delete;
    ProcessLogging& operator=(const ProcessLogging&) = delete;
    ProcessLogging(ProcessLogging&&) = delete;
    ProcessLogging& operator=(ProcessLogging&&) = delete;

    /// Borrow the process logger facade bound to this active logging session.
    [[nodiscard]] const logging::SpdlogLogger& logger() const noexcept { return logger_; }

private:
    struct SilentTag {};

    explicit ProcessLogging(SilentTag);

    logging::Session session_;
    logging::LevelScope level_;
    logging::SpdlogLogger logger_{};
};

/// Report an unhandled startup exception through the default logger before
/// tearing down the logging pipeline. Safe when ProcessLogging failed to start.
void report_bootstrap_failure(const std::exception& error) noexcept;

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_PROCESS_LOGGING_H
