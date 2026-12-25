#include "session.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <yaddnsc/sdk/driver_abi.h>

#include "coro/cancel_scope.h"
#include "coro/cancelled.h"
#include "coro/nursery.hpp"
#include "coro/offload.hpp"
#include "coro/scope.hpp"
#include "coro/with_nursery.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/error.h"
#include "infrastructure/plugin/detail/abi_result.h"
#include "infrastructure/plugin/detail/abi_string.h"
#include "infrastructure/plugin/detail/host_services.h"
#include "infrastructure/plugin/sync/driver_instance.h"
#include "infrastructure/plugin/sync/host_services.h"

namespace plugin {
namespace {

struct DestroyPhase {
    HostServicesContext& context;

    ~DestroyPhase() noexcept { context.set_phase(HostServicesContext::Phase::DESTROY); }
};

template<typename InvokeFn, typename MapFailure>
[[nodiscard]] DriverSessionOutcome execute_sync_cycle(const std::shared_ptr<const SyncPluginPackage>& package,
                                                      Bridge* bridge, const logging::ExternalLogger& logger,
                                                      const std::shared_ptr<BridgeSession>& session,
                                                      const HostServicesContext::Phase active_phase,
                                                      const std::string_view entry_name, InvokeFn&& invoke,
                                                      MapFailure&& map_failure) {
    const std::string_view driver_name = package->descriptor().name;
    if (session->cancelled()) {
        return DriverSessionOutcome{{}, true};
    }

    HostServicesContext context{bridge, logger, session};
    const auto services = context.make_services_v1_1();
    yaddnsc_error create_error{};
    create_error.struct_size = static_cast<std::uint32_t>(sizeof(create_error));
    yaddnsc_driver* handle = nullptr;
    const auto create_status = package->create(services.base, &handle, create_error);
    if (create_status != YADDNSC_STATUS_OK || handle == nullptr) {
        if (create_status == YADDNSC_STATUS_CANCELLED) {
            return DriverSessionOutcome{{}, true};
        }
        if (create_status == YADDNSC_STATUS_OK || !detail::has_valid_plugin_error(create_error, create_status)) {
            return DriverSessionOutcome{std::unexpected(detail::invalid_plugin_result(driver_name, "create")), false};
        }
        return DriverSessionOutcome{std::unexpected(map_failure(create_status, detail::to_view(create_error.message),
                                                                create_error.retry_after_seconds)),
                                    false};
    }

    DriverInstance instance{package, handle};
    const DestroyPhase destroy_phase{context};
    yaddnsc_error error{};
    error.struct_size = static_cast<std::uint32_t>(sizeof(error));
    context.set_phase(active_phase);
    const auto status = invoke(instance, error);
    context.set_phase(HostServicesContext::Phase::DESTROY);
    context.rethrow_defect();
    if (status == YADDNSC_STATUS_OK) {
        return DriverSessionOutcome{{}, false};
    }
    if (status == YADDNSC_STATUS_CANCELLED) {
        return DriverSessionOutcome{{}, true};
    }
    if (!detail::has_valid_plugin_error(error, status)) {
        return DriverSessionOutcome{std::unexpected(detail::invalid_plugin_result(driver_name, entry_name)), false};
    }
    return DriverSessionOutcome{
        std::unexpected(map_failure(status, detail::to_view(error.message), error.retry_after_seconds)), false};
}

}  // namespace

void SyncDriverSession::BridgeState::register_call(const std::shared_ptr<BridgeCall>& call) {
    calls.push_back(call);
}

void SyncDriverSession::BridgeState::unregister_call(const std::shared_ptr<BridgeCall>& call) noexcept {
    std::erase_if(calls, [&call](const auto& tracked) { return tracked.lock() == call; });
}

SyncDriverSession::SyncDriverSession(std::shared_ptr<const SyncPluginPackage> package,
                                     domain::DriverUpdateCommand command, SessionDependencies dependencies)
    : package_(std::move(package)), dependencies_(std::move(dependencies)),
      bridge_(std::make_shared<Bridge>(dependencies_.poster, dependencies_.cycle_nursery, dependencies_.http,
                                       dependencies_.exchange_budget)),
      state_(std::make_shared<BridgeState>()), payload_(std::move(command)) {}

SyncDriverSession::SyncDriverSession(std::shared_ptr<const SyncPluginPackage> package, std::string driver_param_json,
                                     SessionDependencies dependencies)
    : package_(std::move(package)), dependencies_(std::move(dependencies)), state_(std::make_shared<BridgeState>()),
      payload_(std::move(driver_param_json)) {}

void SyncDriverSession::request_cancel() noexcept {
    state_->cancelled_flag.store(true, std::memory_order_release);
    if (state_->worker_scope != nullptr) {
        state_->worker_scope->cancel();
    }
    cancel_calls();
}

void SyncDriverSession::cancel_calls() noexcept {
    for (const auto& tracked : state_->calls) {
        if (const auto call = tracked.lock()) {
            call->cancel_on_loop();
        }
    }
}

coro::Task<DriverSessionOutcome> SyncDriverSession::run() {
    if (state_->cancelled()) {
        co_return DriverSessionOutcome{{}, true};
    }

    DriverSessionOutcome session_outcome;
    try {
        co_await coro::with_nursery(
            [this, &session_outcome](coro::Nursery& group) -> coro::Task<void> {
                state_->lifetime = coro::nursery_token(group);
                auto outcome = co_await coro::with_cancel_scope(
                    [this](coro::CancelScope& scope) -> coro::Task<DriverSessionOutcome> {
                        struct WorkerScopeGuard {
                            BridgeState& state;
                            ~WorkerScopeGuard() noexcept { state.worker_scope = nullptr; }
                        } guard{*state_};
                        state_->worker_scope = &scope;
                        if (state_->cancelled()) {
                            scope.cancel();
                        }
                        co_return co_await coro::offload_joined([this] { return run_operation(); });
                    });
                if (outcome.cancelled) {
                    session_outcome.plugin_cancelled = true;
                } else {
                    session_outcome = std::move(*outcome);
                }
                if (state_->cancelled() || session_outcome.plugin_cancelled) {
                    cancel_calls();
                }
            },
            coro::NurseryPolicy::SUPERVISOR);
    } catch (const coro::Cancelled&) {
        state_->cancelled_flag.store(true, std::memory_order_release);
        session_outcome.plugin_cancelled = true;
        cancel_calls();
    }

    co_return session_outcome;
}

DriverSessionOutcome SyncDriverSession::run_operation() {
    const std::string_view driver_name = package_->descriptor().name;
    if (const auto* command = std::get_if<domain::DriverUpdateCommand>(&payload_)) {
        const std::string ip_address = command->ip_address.to_string();
        const auto record_kind = domain::record_kind_to_str(command->record_kind);
        const yaddnsc_update_request request = detail::make_update_request(*command, ip_address, record_kind);
        return execute_sync_cycle(
            package_, bridge_.get(), dependencies_.logger, state_, HostServicesContext::Phase::UPDATE, "update",
            [&request](const DriverInstance& instance, yaddnsc_error& error) {
                return instance.update(request, error);
            },
            [driver_name, fqdn = std::string_view{command->fqdn}](
                const yaddnsc_status status, const std::string_view message, const std::uint32_t retry_after_seconds) {
                return detail::map_error(status, message, driver_name, fqdn, retry_after_seconds);
            });
    }

    const auto& driver_param_json = std::get<std::string>(payload_);
    const yaddnsc_string param{driver_param_json.data(), driver_param_json.size()};
    return execute_sync_cycle(
        package_, bridge_.get(), dependencies_.logger, state_, HostServicesContext::Phase::VALIDATE, "validate",
        [param](const DriverInstance& instance, yaddnsc_error& error) { return instance.validate(param, error); },
        [driver_name](const yaddnsc_status status, const std::string_view message, const std::uint32_t) {
            return detail::map_validate_error(status, message, driver_name);
        });
}

}  // namespace plugin
