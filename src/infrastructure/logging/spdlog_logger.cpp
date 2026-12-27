#include "spdlog_logger.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>
#include <unordered_set>

#include <spdlog/spdlog.h>

#include "infrastructure/logging/level_mapping.h"

namespace logging {
namespace {

constexpr std::size_t MAX_INTERNED_STRINGS = 1024;
constexpr std::size_t MAX_INTERNED_LENGTH = 256;

struct StringHash {
    using is_transparent = void;

    [[nodiscard]] static std::size_t operator()(const std::string_view value) noexcept {
        return std::hash<std::string_view>{}(value);
    }
};

struct StringEqual {
    using is_transparent = void;

    [[nodiscard]] static bool operator()(const std::string_view lhs, const std::string_view rhs) noexcept {
        return lhs == rhs;
    }
};

/// Intern a plugin-supplied file/function name into a bounded pool so the async
/// drain thread can still format `%s`/`%#` after the caller's views are gone.
///
/// Empty strings map to `nullptr`. Strings longer than MAX_INTERNED_LENGTH or
/// arriving once MAX_INTERNED_STRINGS entries are already interned return the
/// static fallback literal instead of growing heap storage without bound.
[[nodiscard]] const char* intern_source_string(const std::string_view value, const char* overflow_fallback) {
    if (value.empty()) {
        return nullptr;
    }
    if (value.size() > MAX_INTERNED_LENGTH) {
        return overflow_fallback;
    }
    static std::mutex mutex;
    static std::unordered_set<std::string, StringHash, StringEqual> pool;
    const std::lock_guard lock(mutex);
    if (const auto it = pool.find(value); it != pool.end()) {
        return it->c_str();
    }
    if (pool.size() >= MAX_INTERNED_STRINGS) {
        return overflow_fallback;
    }
    return pool.emplace(value).first->c_str();
}

}  // namespace

bool SpdlogLogger::is_enabled(const app::LogLevel level) const {
    const auto logger = spdlog::default_logger();
    return logger != nullptr && logger->should_log(to_spdlog_level(level));
}

void SpdlogLogger::log(const app::LogLevel level, const std::string_view message,
                       const std::source_location& loc) const {
    const auto logger = spdlog::default_logger();
    if (logger == nullptr) {
        return;  // pipeline shut down — drop instead of dereferencing null
    }
    const auto spd_level = to_spdlog_level(level);
    if (!logger->should_log(spd_level)) {
        return;
    }
    const spdlog::source_loc spd_loc{loc.file_name(), static_cast<std::int32_t>(loc.line()), loc.function_name()};
    logger->log(spd_loc, spd_level, spdlog::string_view_t(message.data(), message.size()));
}

void SpdlogLogger::log_external(const app::LogLevel level, const std::string_view message, const std::string_view file,
                                const int line, const std::string_view function) const {
    const auto logger = spdlog::default_logger();
    if (logger == nullptr) {
        return;  // pipeline shut down — drop instead of dereferencing null
    }
    const auto spd_level = to_spdlog_level(level);
    if (!logger->should_log(spd_level)) {
        return;  // never intern strings for filtered-out records
    }
    const char* const interned_file = intern_source_string(file, "<plugin>");
    const char* const interned_func = intern_source_string(function, nullptr);
    const spdlog::source_loc spd_loc{interned_file, interned_file != nullptr ? static_cast<std::int32_t>(line) : 0,
                                     interned_func};
    logger->log(spd_loc, spd_level, spdlog::string_view_t(message.data(), message.size()));
}

}  // namespace logging
