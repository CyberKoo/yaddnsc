#ifndef YADDNSC_COMPOSITION_SHARED_PROCESS_LOGGING_HPP
#define YADDNSC_COMPOSITION_SHARED_PROCESS_LOGGING_HPP

#include <cstdlib>
#include <exception>
#include <optional>

#include <spdlog/spdlog.h>

#include "infrastructure/logging/async_logging.h"

namespace Composition {

/// RAII owner of the process-wide log level for one execution scope.
class LogLevelScope {
public:
    explicit LogLevelScope(std::optional<spdlog::level::level_enum> requested);

    ~LogLevelScope() noexcept;

    LogLevelScope(const LogLevelScope&) = delete;
    LogLevelScope& operator=(const LogLevelScope&) = delete;
    LogLevelScope(LogLevelScope&&) = delete;
    LogLevelScope& operator=(LogLevelScope&&) = delete;

private:
    spdlog::level::level_enum previous_level_;
    spdlog::level::level_enum previous_flush_level_;
};

namespace internal {

/// Own the asynchronous logging pipeline around one execution action. The
/// action chooses its own operational error presentation; infrastructure
/// defects are logged at this process boundary before the final drain.
template<typename Action>
[[nodiscard]] int with_logging(std::optional<spdlog::level::level_enum> requested, Action&& action) {
    int exit_code = EXIT_FAILURE;
    try {
        logging::initialize();
        {
            LogLevelScope log_level{requested};
            exit_code = action();
        }
    } catch (const std::exception& error) {
        SPDLOG_CRITICAL("Unhandled exception. Error: {}", error.what());
    }
    logging::shutdown();
    return exit_code;
}

}  // namespace internal
}  // namespace Composition

#endif  // YADDNSC_COMPOSITION_SHARED_PROCESS_LOGGING_HPP
