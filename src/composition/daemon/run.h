#ifndef YADDNSC_COMPOSITION_DAEMON_RUN_H
#define YADDNSC_COMPOSITION_DAEMON_RUN_H

#include <optional>

#include "application/ports/log_level.h"
#include "application/requests.h"
#include "application/tasks/main_loop.h"

namespace composition::daemon {

/// Own the long-running process lifecycle, including stop signals, logging,
/// dependency assembly and the update loop. Call on the main thread.
/// A nullopt log level uses the daemon default (app::LogLevel::INFO).
[[nodiscard]] int run(const app::DaemonRequest& request, std::optional<app::LogLevel> log_level = std::nullopt);

namespace detail {
[[nodiscard]] int run_exit_code(app::MainLoopOutcome outcome) noexcept;
}  // namespace detail

}  // namespace composition::daemon

#endif  // YADDNSC_COMPOSITION_DAEMON_RUN_H
