#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_SESSION_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_SESSION_H

#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "coro/cancel_slot.hpp"
#include "domain/update/driver_update_command.h"
#include "infrastructure/plugin/detail/driver_session.h"
#include "infrastructure/plugin/detail/session_dependencies.h"
#include "infrastructure/plugin/sync/bridge.h"
#include "infrastructure/plugin/sync/package.h"

namespace plugin {

/// One synchronous update or validation cycle. The run coroutine owns its
/// worker and bridge nursery through real retirement before returning.
class SyncDriverSession final : public DriverSession {
public:
    SyncDriverSession(std::shared_ptr<const SyncPluginPackage> package, domain::DriverUpdateCommand command,
                      std::shared_ptr<const SessionDependencies> dependencies);
    SyncDriverSession(std::shared_ptr<const SyncPluginPackage> package, std::string driver_param_json,
                      std::shared_ptr<const SessionDependencies> dependencies);

    [[nodiscard]] coro::Task<DriverSessionOutcome> run() override;
    void request_cancel() noexcept override;

private:
    struct BridgeState final : BridgeSession {
        coro::NurseryToken lifetime;
        std::vector<std::weak_ptr<BridgeCall>> calls;
        coro::CancelSlot cancel_slot;

        [[nodiscard]] coro::NurseryToken admission_token() const override { return lifetime; }

        [[nodiscard]] bool cancelled() const noexcept override { return cancel_slot.cancelled(); }

        void register_call(const std::shared_ptr<BridgeCall>& call) override;
        void unregister_call(const std::shared_ptr<BridgeCall>& call) noexcept override;
    };

    using Payload = std::variant<domain::DriverUpdateCommand, std::string>;

    [[nodiscard]] DriverSessionOutcome run_operation();
    void cancel_calls() noexcept;

    std::shared_ptr<const SyncPluginPackage> package_;
    std::shared_ptr<const SessionDependencies> dependencies_;
    std::shared_ptr<BridgeState> state_;
    Payload payload_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_SESSION_H
