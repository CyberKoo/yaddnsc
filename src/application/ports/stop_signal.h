#ifndef YADDNSC_APPLICATION_PORTS_STOP_SIGNAL_H
#define YADDNSC_APPLICATION_PORTS_STOP_SIGNAL_H

#include "coro/task.hpp"

namespace app {

/// Process stop-signal port: exposes the latched stop query and a cancellable
/// wait for shutdown requests.
class StopSignalPort {
public:
    virtual ~StopSignalPort() = default;

    StopSignalPort(const StopSignalPort&) = delete;
    StopSignalPort& operator=(const StopSignalPort&) = delete;

    /// Latched process stop request; safe to query before launching work.
    [[nodiscard]] virtual bool stop_requested() const noexcept = 0;

    /// Cancellable wait for that same request, including an earlier arrival.
    [[nodiscard]] virtual coro::Task<void> wait_for_stop() = 0;

protected:
    StopSignalPort() = default;
    StopSignalPort(StopSignalPort&&) noexcept = default;
    StopSignalPort& operator=(StopSignalPort&&) noexcept = default;
};

}  // namespace app

#endif  // YADDNSC_APPLICATION_PORTS_STOP_SIGNAL_H
