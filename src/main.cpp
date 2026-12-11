#include <variant>

#include "application/requests.h"
#include "cli/parser.h"
#include "composition/diagnostics/runner.h"
#include "daemon/run.h"

int main(int argc, char* argv[]) {
    const auto parsed = Cli::parse(argc, argv);
    if (!parsed.command.has_value()) {
        return parsed.exit_code;
    }

    if (const auto* daemon = std::get_if<app::DaemonRequest>(&*parsed.command)) {
        return Daemon::run(*daemon);
    }
    return Composition::run_diagnostic(std::get<app::DiagnosticRequest>(*parsed.command));
}
