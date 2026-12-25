#include <variant>

#include "application/requests.h"
#include "cli/parser.h"
#include "cli/presenter.h"
#include "composition/daemon/run.h"
#include "composition/diagnostics/runner.h"

int main(int argc, char* argv[]) {
    const auto parsed = Cli::parse(argc, argv);
    if (const auto* exit = std::get_if<Cli::EarlyExit>(&parsed)) {
        return exit->code;
    }

    if (const auto* error = std::get_if<Cli::ParseError>(&parsed)) {
        return Cli::present_error(error->message);
    }

    const auto& invocation = std::get<Cli::Invocation>(parsed);
    if (const auto* daemon = std::get_if<app::DaemonRequest>(&invocation.command)) {
        return Daemon::run(*daemon, invocation.log_level);
    }

    return Composition::run_diagnostic(std::get<app::DiagnosticRequest>(invocation.command), invocation.log_level);
}
