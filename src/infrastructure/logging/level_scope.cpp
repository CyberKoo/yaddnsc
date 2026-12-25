//
// logging — RAII scope guard for process-wide log verbosity (implementation).
//

#include "level_scope.h"

#include <optional>

#include <spdlog/common.h>
#include <spdlog/spdlog.h>

#include "infrastructure/logging/level_mapping.h"

namespace logging {

LevelScope::LevelScope(const std::optional<app::LogLevel> requested) {
    if (!requested.has_value()) {
        return;
    }
    apply(static_cast<int>(to_spdlog_level(*requested)));
}

LevelScope LevelScope::silent() {
    return LevelScope{SilentTag{}};
}

LevelScope::LevelScope(SilentTag) {
    apply(static_cast<int>(spdlog::level::off));
}

void LevelScope::apply(const int target_level) {
    const auto logger = spdlog::default_logger();
    if (logger == nullptr) {
        return;
    }
    const auto level = static_cast<spdlog::level::level_enum>(target_level);
    previous_level_ = static_cast<int>(spdlog::get_level());
    previous_flush_level_ = static_cast<int>(logger->flush_level());
    active_ = true;

    spdlog::set_level(level);
    if (level <= spdlog::level::debug) {
        spdlog::flush_on(spdlog::level::debug);
    }
    SPDLOG_DEBUG("Log level set to {}", spdlog::level::to_string_view(level));
}

LevelScope::~LevelScope() noexcept {
    if (!active_) {
        return;
    }
    try {
        if (spdlog::default_logger() == nullptr) {
            return;
        }
        spdlog::set_level(static_cast<spdlog::level::level_enum>(previous_level_));
        spdlog::flush_on(static_cast<spdlog::level::level_enum>(previous_flush_level_));
    } catch (...) {
        // Destructor must not throw.
    }
}

}  // namespace logging
