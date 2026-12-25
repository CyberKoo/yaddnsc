#include "process_logging.h"

#include <cstdlib>
#include <exception>
#include <functional>
#include <optional>

#include <spdlog/spdlog.h>

#include "infrastructure/logging/async_logging.h"
#include "infrastructure/logging/level_scope.h"

namespace Composition::internal {
namespace {

template<typename ScopeFactory>
[[nodiscard]] int run_with_session(ScopeFactory&& make_scope, const std::function<int()>& action) {
    int exit_code = EXIT_FAILURE;
    try {
        const logging::Session session;
        try {
            const auto log_level = make_scope();
            exit_code = action();
        } catch (const std::exception& error) {
            SPDLOG_CRITICAL("Unhandled exception. Error: {}", error.what());
        }
    } catch (const std::exception& error) {
        SPDLOG_CRITICAL("Unhandled exception. Error: {}", error.what());
    }
    return exit_code;
}

}  // namespace

int with_logging(const std::optional<app::LogLevel> requested, const std::function<int()>& action) {
    return run_with_session([requested] { return logging::LevelScope{requested}; }, action);
}

int with_logging_off(const std::function<int()>& action) {
    return run_with_session([] { return logging::LevelScope::silent(); }, action);
}

}  // namespace Composition::internal
