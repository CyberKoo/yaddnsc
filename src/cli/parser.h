#ifndef YADDNSC_CLI_PARSER_H
#define YADDNSC_CLI_PARSER_H

#include <cstdlib>
#include <optional>
#include <string>
#include <variant>

#include "application/ports/log_level.h"

#include "command.h"

namespace cli {

/// Parsed command invocation paired with its optional process-wide log override.
struct Invocation {
    Command command;
    std::optional<app::LogLevel> log_level{};  ///< nullopt keeps the logging backend default
};

/// Early-exit outcome when CLI11 handled the request directly (--help, --version,
/// or a CLI11 option/argument error).
struct EarlyExit {
    int code{EXIT_SUCCESS};
};

/// Structured parse rejection for caller presentation (e.g. missing subcommand).
struct ParseError {
    std::string message;
};

/// Result of parsing the command line: an invocation to execute, a CLI11 early
/// exit, or a structured parse error for the entry point to present.
using ParseResult = std::variant<Invocation, EarlyExit, ParseError>;

/// Parse argv into semantic application requests. Callbacks only fill the
/// command variant — no configuration loading, plugin loading, DNS or interface
/// queries and no global log-level changes happen here. The process-wide logging
/// override is returned separately from the command request.
[[nodiscard]] ParseResult parse(int argc, char* argv[]);

}  // namespace cli

#endif  // YADDNSC_CLI_PARSER_H
