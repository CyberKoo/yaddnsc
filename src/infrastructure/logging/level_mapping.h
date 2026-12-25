#ifndef YADDNSC_INFRASTRUCTURE_LOGGING_LEVEL_MAPPING_H
#define YADDNSC_INFRASTRUCTURE_LOGGING_LEVEL_MAPPING_H

#include <spdlog/common.h>

#include "application/ports/log_level.h"

namespace logging {

/// Translate an application log severity into the central spdlog backend level.
/// Out-of-range enum values fall back to info so invalid values remain visible.
[[nodiscard]] constexpr spdlog::level::level_enum to_spdlog_level(const app::LogLevel level) noexcept {
    switch (level) {
        case app::LogLevel::TRACE:
            return spdlog::level::trace;
        case app::LogLevel::DEBUG:
            return spdlog::level::debug;
        case app::LogLevel::INFO:
            return spdlog::level::info;
        case app::LogLevel::WARN:
            return spdlog::level::warn;
        case app::LogLevel::ERROR:
            return spdlog::level::err;
        case app::LogLevel::CRITICAL:
            return spdlog::level::critical;
    }
    return spdlog::level::info;
}

}  // namespace logging

#endif  // YADDNSC_INFRASTRUCTURE_LOGGING_LEVEL_MAPPING_H
