#ifndef YADDNSC_CLI_PARSER_H
#define YADDNSC_CLI_PARSER_H

#include <cstdlib>
#include <optional>
#include <variant>

#include "application/ports/log_level.h"

#include "command.h"

namespace Cli {

/// Parsed command invocation paired with its optional process-wide log override.
struct Invocation {
    Command command;
    std::optional<app::LogLevel> log_level{};  ///< nullopt keeps the logging backend default
};

/// Early-exit outcome when parsing handled the request (--help, --version, or rejection).
struct EarlyExit {
    int code{EXIT_SUCCESS};
};

/// Result of parsing the command line: either an invocation to execute or an exit code.
using ParseResult = std::variant<Invocation, EarlyExit>;

/// Parse argv into semantic application requests. Callbacks only fill the
/// command variant — no configuration loading, plugin loading, DNS or interface
/// queries and no global log-level changes happen here. The process-wide logging
/// override is returned separately from the command request. --help/--version and parse errors
/// print through CLI11; every other rejection — including the no-subcommand
/// fallback — is presented through Cli::present_error, so the wording and the
/// exit code stay the presenter's single source.
[[nodiscard]] ParseResult parse(int argc, char* argv[]);

}  // namespace Cli

#endif  // YADDNSC_CLI_PARSER_H
