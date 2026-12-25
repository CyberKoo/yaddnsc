#ifndef YADDNSC_COMPOSITION_SHARED_PROCESS_LOGGING_H
#define YADDNSC_COMPOSITION_SHARED_PROCESS_LOGGING_H

#include <functional>
#include <optional>

#include "application/ports/log_level.h"

namespace Composition::internal {

/// Own the asynchronous logging pipeline with an optional application-level override.
[[nodiscard]] int with_logging(std::optional<app::LogLevel> requested, const std::function<int()>& action);

/// Own the asynchronous logging pipeline with all log emission suppressed.
[[nodiscard]] int with_logging_off(const std::function<int()>& action);

}  // namespace Composition::internal

#endif  // YADDNSC_COMPOSITION_SHARED_PROCESS_LOGGING_H
