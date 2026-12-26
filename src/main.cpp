#include <variant>

#include "application/requests.h"
#include "cli/parser.h"
#include "cli/presenter.h"
#include "composition/daemon/run.h"
#include "composition/diagnostics/runner.h"

int main(int argc, char* argv[]) {
    const auto parsed = cli::parse(argc, argv);
    if (const auto* exit = std::get_if<cli::EarlyExit>(&parsed)) {
        return exit->code;
    }

    if (const auto* error = std::get_if<cli::ParseError>(&parsed)) {
        return cli::present_error(error->message);
    }

    const auto& invocation = std::get<cli::Invocation>(parsed);
    if (const auto* daemon = std::get_if<app::DaemonRequest>(&invocation.command)) {
        return composition::daemon::run(*daemon, invocation.log_level);
    }

    return composition::run_diagnostic(std::get<app::DiagnosticRequest>(invocation.command), invocation.log_level);
}
