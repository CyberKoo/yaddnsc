#include "process_logging.h"

#include <exception>
#include <optional>

#include <spdlog/spdlog.h>

#include "application/ports/log_level.h"
#include "infrastructure/logging/async_logging.h"
#include "infrastructure/logging/level_scope.h"

namespace Composition::internal {

ProcessLogging::ProcessLogging(const std::optional<app::LogLevel> requested) : session_(), level_(requested) {}

ProcessLogging::ProcessLogging(SilentTag) : session_(), level_(logging::LevelScope::silent()) {}

ProcessLogging ProcessLogging::silent() {
    return ProcessLogging{SilentTag{}};
}

ProcessLogging::~ProcessLogging() noexcept = default;

void report_bootstrap_failure(const std::exception& error) noexcept {
    try {
        SPDLOG_CRITICAL("Unhandled exception. Error: {}", error.what());
    } catch (...) {
        // Best-effort diagnostic at the top-level exit boundary; never terminate.
    }
    logging::shutdown();
}

}  // namespace Composition::internal
