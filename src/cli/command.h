#ifndef YADDNSC_CLI_COMMAND_H
#define YADDNSC_CLI_COMMAND_H

#include <variant>

#include "application/requests.h"

namespace Cli {

/// Top-level parsed process mode. Only main inspects this variant to choose
/// between the long-running daemon and one-shot diagnostics.
using Command = std::variant<app::DaemonRequest, app::DiagnosticRequest>;

}  // namespace Cli

#endif  // YADDNSC_CLI_COMMAND_H
