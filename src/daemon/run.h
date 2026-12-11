#ifndef YADDNSC_DAEMON_RUN_H
#define YADDNSC_DAEMON_RUN_H

#include "application/requests.h"
#include "application/tasks/main_loop.h"

namespace Daemon {

/// Own the long-running process lifecycle, including stop signals, logging,
/// dependency assembly and the update loop. Call on the main thread.
[[nodiscard]] int run(const app::DaemonRequest& request);

namespace internal {
[[nodiscard]] int run_exit_code(app::MainLoopOutcome outcome) noexcept;
}  // namespace internal

}  // namespace Daemon

#endif  // YADDNSC_DAEMON_RUN_H
