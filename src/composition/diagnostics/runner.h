#ifndef YADDNSC_COMPOSITION_DIAGNOSTICS_RUNNER_H
#define YADDNSC_COMPOSITION_DIAGNOSTICS_RUNNER_H

#include "application/requests.h"

namespace Composition {

/// Execute one-shot diagnostic requests with their logging and presentation
/// boundaries. This entry point does not own the daemon lifecycle.
[[nodiscard]] int run_diagnostic(const app::DiagnosticRequest& request);

}  // namespace Composition

#endif  // YADDNSC_COMPOSITION_DIAGNOSTICS_RUNNER_H
