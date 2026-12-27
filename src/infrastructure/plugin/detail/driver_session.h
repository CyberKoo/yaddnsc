#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_DRIVER_SESSION_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_DRIVER_SESSION_H

#include <expected>

#include "coro/task.hpp"
#include "domain/error/error.h"

namespace plugin {

using DriverSessionResult = std::expected<void, domain::DriverError>;

struct DriverSessionOutcome {
    DriverSessionResult result;
    bool plugin_cancelled{false};
};

/// One update or validation protocol execution. The CycleRunner calls run()
/// once on the loop thread; concrete sessions must complete all worker/HTTP
/// retirement before run() returns. request_cancel() is idempotent and called
/// on the loop thread by the runner's cancellation watcher.
class DriverSession {
public:
    virtual ~DriverSession() = default;

    DriverSession(const DriverSession&) = delete;
    DriverSession& operator=(const DriverSession&) = delete;
    DriverSession(DriverSession&&) = delete;
    DriverSession& operator=(DriverSession&&) = delete;

    [[nodiscard]] virtual coro::Task<DriverSessionOutcome> run() = 0;
    virtual void request_cancel() noexcept = 0;

protected:
    DriverSession() = default;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_DRIVER_SESSION_H
