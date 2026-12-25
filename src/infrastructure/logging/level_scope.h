//
// logging — RAII scope guard for process-wide log verbosity.
//

#ifndef YADDNSC_INFRASTRUCTURE_LOGGING_LEVEL_SCOPE_H
#define YADDNSC_INFRASTRUCTURE_LOGGING_LEVEL_SCOPE_H

#include <optional>

#include "application/ports/log_level.h"

namespace logging {

/// RAII owner of the process-wide log level and flush threshold for one scope.
///
/// Constructing with `std::nullopt` leaves the active level untouched and turns
/// destruction into a no-op so nested overrides are not clobbered. All
/// operations tolerate a null default logger safely.
class LevelScope {
public:
    explicit LevelScope(std::optional<app::LogLevel> requested);

    /// Construct a scope that suppresses all log emission (`off`).
    [[nodiscard]] static LevelScope silent();

    /// Whether infrastructure and loop TRACE logs were compiled into this build.
    [[nodiscard]] static bool trace_compiled_in() noexcept;

    ~LevelScope() noexcept;

    LevelScope(const LevelScope&) = delete;
    LevelScope& operator=(const LevelScope&) = delete;
    LevelScope(LevelScope&&) = delete;
    LevelScope& operator=(LevelScope&&) = delete;

private:
    struct SilentTag {};

    explicit LevelScope(SilentTag);

    void apply(int target_level);

    bool active_{false};
    int previous_level_{0};
    int previous_flush_level_{0};
};

}  // namespace logging

#endif  // YADDNSC_INFRASTRUCTURE_LOGGING_LEVEL_SCOPE_H
