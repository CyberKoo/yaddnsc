#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_SESSION_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_SESSION_H

#include <atomic>
#include <cassert>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <yaddnsc/sdk/driver_abi.h>

#include "domain/update/driver_update_command.h"
#include "infrastructure/plugin/async/http.h"
#include "infrastructure/plugin/async/package.h"
#include "infrastructure/plugin/async/services.h"
#include "infrastructure/plugin/async/step.hpp"
#include "infrastructure/plugin/detail/driver_session.h"
#include "infrastructure/plugin/detail/session_dependencies.h"

namespace plugin {

/// One async ABI protocol session. Only this object's owning coroutine mutates
/// ABI handle/phase state; its HTTP actor owns all network operation state.
class AsyncDriverSession final : public DriverSession {
public:
    AsyncDriverSession(std::shared_ptr<const AsyncPluginPackage> package, domain::DriverUpdateCommand command,
                       std::shared_ptr<const SessionDependencies> dependencies);
    AsyncDriverSession(std::shared_ptr<const AsyncPluginPackage> package, std::string driver_param_json,
                       std::shared_ptr<const SessionDependencies> dependencies);

    ~AsyncDriverSession() noexcept override { assert(handle_ == nullptr); }

    [[nodiscard]] coro::Task<DriverSessionOutcome> run() override;
    void request_cancel() noexcept override;

private:
    using Payload = std::variant<domain::DriverUpdateCommand, std::string>;

    [[nodiscard]] bool is_cancelled() const noexcept { return cancelled_.load(std::memory_order_acquire); }

    [[nodiscard]] coro::Task<DriverSessionOutcome> run_update();
    [[nodiscard]] coro::Task<DriverSessionOutcome> run_validation();
    [[nodiscard]] coro::Task<DriverSessionOutcome> execute_update();
    [[nodiscard]] coro::Task<DriverSessionOutcome> deliver_cancel(std::string_view fqdn);
    [[nodiscard]] coro::Task<DriverSessionOutcome> cancel_update(std::string_view fqdn);
    [[nodiscard]] coro::Task<std::optional<DriverSessionOutcome>> settle_pending_step(
        const detail::AsyncStepOutcome& step, std::string_view entry, std::string_view fqdn);
    [[nodiscard]] bool apply_commands(bool terminal);

    [[nodiscard]] detail::AsyncStepOutcome create_step();
    [[nodiscard]] detail::AsyncStepOutcome begin_step();
    [[nodiscard]] detail::AsyncStepOutcome resume_step(const AsyncEventPacket& event);
    [[nodiscard]] detail::AsyncStepOutcome destroy_step();
    [[nodiscard]] bool finish_step(const detail::AsyncStepOutcome& outcome, std::string_view entry,
                                   DriverSessionResult& result, bool& plugin_cancelled,
                                   std::optional<std::string_view> fqdn = std::nullopt);

    std::shared_ptr<const AsyncPluginPackage> package_;
    std::shared_ptr<const SessionDependencies> dependencies_;
    std::atomic<bool> cancelled_{false};
    std::optional<AsyncHttpPump> pump_;
    HostAsyncServicesContext services_;
    AsyncStepCommands commands_;
    yaddnsc_async_driver* handle_{nullptr};
    Payload payload_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_SESSION_H
