//
// logging — out-of-image diagnostic log sink (e.g. plugin Host Services).
//
// Plugin log records arrive across the C ABI with plain-data file/line/function
// metadata rather than a compiler-synthesised std::source_location. Separating
// this sink from app::LoggerPort keeps ABI-specific logging out of the
// application port contract while still forwarding every plugin record through
// the central logging pipeline.
//

#ifndef YADDNSC_INFRASTRUCTURE_LOGGING_EXTERNAL_LOGGER_H
#define YADDNSC_INFRASTRUCTURE_LOGGING_EXTERNAL_LOGGER_H

#include <string_view>

#include "application/ports/log_level.h"

namespace logging {

/// Thread-safe sink for records whose source location arrives as plain data.
class ExternalLogger {
public:
    virtual ~ExternalLogger() = default;

    /// Whether `level` would be emitted — lets callers skip formatting work.
    [[nodiscard]] virtual bool is_enabled(app::LogLevel level) const = 0;

    /// Emit one already-formatted record with an explicit source location.
    /// Empty `file` or `function` views indicate no location metadata.
    /// @note Implementations must be thread-safe.
    virtual void log_external(app::LogLevel level, std::string_view message, std::string_view file, int line,
                              std::string_view function) const = 0;
};

}  // namespace logging

#endif  // YADDNSC_INFRASTRUCTURE_LOGGING_EXTERNAL_LOGGER_H
