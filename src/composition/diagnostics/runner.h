#ifndef YADDNSC_COMPOSITION_DIAGNOSTICS_RUNNER_H
#define YADDNSC_COMPOSITION_DIAGNOSTICS_RUNNER_H

#include <optional>

#include "application/ports/log_level.h"
#include "application/requests.h"

namespace composition {

/// Execute one-shot diagnostic requests with their logging and presentation
/// boundaries. This entry point does not own the daemon lifecycle.
/// A nullopt log level uses the diagnostic default (app::LogLevel::WARN);
/// quiet config tests suppress logging regardless of the requested level.
[[nodiscard]] int run_diagnostic(const app::DiagnosticRequest& request,
                                 std::optional<app::LogLevel> log_level = std::nullopt);

}  // namespace composition

#endif  // YADDNSC_COMPOSITION_DIAGNOSTICS_RUNNER_H
