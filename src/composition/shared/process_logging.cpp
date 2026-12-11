#include "process_logging.hpp"

Composition::LogLevelScope::LogLevelScope(const std::optional<spdlog::level::level_enum> requested)
    : previous_level_(spdlog::get_level()), previous_flush_level_(spdlog::default_logger()->flush_level()) {
    if (!requested.has_value()) {
        return;
    }
    spdlog::set_level(*requested);
    if (*requested <= spdlog::level::debug) {
        spdlog::flush_on(spdlog::level::debug);
    }
    SPDLOG_DEBUG("Log level set to {}", spdlog::level::to_string_view(*requested));
}

Composition::LogLevelScope::~LogLevelScope() noexcept {
    spdlog::set_level(previous_level_);
    spdlog::flush_on(previous_flush_level_);
}
