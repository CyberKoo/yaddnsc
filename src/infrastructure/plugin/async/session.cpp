#include "session.h"

#include <atomic>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <yaddnsc/sdk/driver_abi.h>

#include "coro/nursery.hpp"
#include "coro/with_nursery.hpp"
#include "domain/dns/record_kind.h"
#include "infrastructure/plugin/detail/abi_result.h"
#include "infrastructure/plugin/detail/host_services.h"

namespace plugin {

AsyncDriverSession::AsyncDriverSession(std::shared_ptr<const AsyncPluginPackage> package,
                                       domain::DriverUpdateCommand command,
                                       std::shared_ptr<const SessionDependencies> dependencies)
    : package_(std::move(package)), dependencies_(std::move(dependencies)),
      pump_(std::in_place, dependencies_->http, dependencies_->exchange_budget, dependencies_->host.http_pool),
      services_(dependencies_->host.logger, cancelled_), payload_(std::move(command)) {}

AsyncDriverSession::AsyncDriverSession(std::shared_ptr<const AsyncPluginPackage> package, std::string driver_param_json,
                                       std::shared_ptr<const SessionDependencies> dependencies)
    : package_(std::move(package)), dependencies_(std::move(dependencies)),
      services_(dependencies_->host.logger, cancelled_), payload_(std::move(driver_param_json)) {}

void AsyncDriverSession::request_cancel() noexcept {
    cancelled_.store(true, std::memory_order_release);
    if (pump_) {
        pump_->cancel();
    }
}

coro::Task<DriverSessionOutcome> AsyncDriverSession::run() {
    if (is_cancelled()) {
        co_return DriverSessionOutcome{{}, true};
    }
    if (std::holds_alternative<domain::DriverUpdateCommand>(payload_)) {
        co_return co_await run_update();
    }
    co_return co_await run_validation();
}

bool AsyncDriverSession::finish_step(const detail::AsyncStepOutcome& outcome, const std::string_view entry,
                                     DriverSessionResult& result, bool& plugin_cancelled,
                                     const std::optional<std::string_view> fqdn) {
    const auto& driver_name = package_->descriptor().name;
    if (outcome.status == YADDNSC_STATUS_PENDING || !yaddnsc_async_step_status_is_valid(outcome.status)) {
        result = std::unexpected(detail::invalid_plugin_result(driver_name, entry));
        return false;
    }
    if (outcome.status == YADDNSC_STATUS_CANCELLED) {
        plugin_cancelled = true;
        return false;
    }
    if (outcome.status == YADDNSC_STATUS_OK) {
        if (is_cancelled()) {
            plugin_cancelled = true;
            return false;
        }
        return true;
    }
    if (!outcome.error_valid) {
        result = std::unexpected(detail::invalid_plugin_result(driver_name, entry));
        return false;
    }
    result = std::unexpected(
        fqdn ? detail::map_error(outcome.status, outcome.message, driver_name, *fqdn, outcome.retry_after_seconds)
             : detail::map_validate_error(outcome.status, outcome.message, driver_name));
    return false;
}

bool AsyncDriverSession::apply_commands(const bool terminal) {
    auto commands = std::exchange(commands_, {});
    auto applied = pump_->apply(std::move(commands), terminal);
    for (const std::uint64_t op_id : applied.discarded) {
        services_.mark_delivered(op_id);
    }
    return applied.idle;
}

detail::AsyncStepOutcome AsyncDriverSession::create_step() {
    yaddnsc_error error{};
    error.struct_size = static_cast<std::uint32_t>(sizeof(error));
    const HostAsyncServicesContext::StepScope step_scope{services_, HostAsyncServicesContext::Phase::CREATE,
                                                         &commands_};
    yaddnsc_async_driver* handle = nullptr;
    const auto status = package_->async_create(services_.services(), &handle, error);
    handle_ = status == YADDNSC_STATUS_OK ? handle : nullptr;
    return detail::make_step_outcome(status, error);
}

detail::AsyncStepOutcome AsyncDriverSession::begin_step() {
    const auto& command = std::get<domain::DriverUpdateCommand>(payload_);
    const std::string ip_address = command.ip_address.to_string();
    const auto record_kind = domain::record_kind_to_str(command.record_kind);
    yaddnsc_error error{};
    error.struct_size = static_cast<std::uint32_t>(sizeof(error));
    const yaddnsc_update_request request = detail::make_update_request(command, ip_address, record_kind);
    const HostAsyncServicesContext::StepScope step_scope{services_, HostAsyncServicesContext::Phase::BEGIN, &commands_};
    const auto status = package_->async_begin(handle_, request, error);
    return detail::make_step_outcome(status, error);
}

detail::AsyncStepOutcome AsyncDriverSession::resume_step(const AsyncEventPacket& event) {
    yaddnsc_error error{};
    error.struct_size = static_cast<std::uint32_t>(sizeof(error));
    const HostAsyncServicesContext::StepScope step_scope{services_, HostAsyncServicesContext::Phase::RESUME,
                                                         &commands_};
    const auto status = package_->async_resume(handle_, event.event(), error);
    return detail::make_step_outcome(status, error);
}

detail::AsyncStepOutcome AsyncDriverSession::destroy_step() {
    const HostAsyncServicesContext::StepScope step_scope{services_, HostAsyncServicesContext::Phase::DESTROY};
    package_->async_destroy(handle_);
    handle_ = nullptr;
    return detail::make_step_outcome(YADDNSC_STATUS_OK, yaddnsc_error{});
}

coro::Task<DriverSessionOutcome> AsyncDriverSession::deliver_cancel(const std::string_view fqdn) {
    DriverSessionResult result;
    bool plugin_cancelled = false;
    auto cancel_event = make_cancel_event();
    const auto cancelled = co_await detail::run_async_step(
        [this, cancel_event = std::move(cancel_event)] { return resume_step(*cancel_event); });
    services_.rethrow_defect();
    [[maybe_unused]] const bool idle = apply_commands(true);
    if (cancelled.status == YADDNSC_STATUS_PENDING) {
        result = std::unexpected(detail::invalid_plugin_result(package_->descriptor().name, "async cancel"));
    } else {
        [[maybe_unused]] const bool cancel_finished =
            finish_step(cancelled, "async cancel", result, plugin_cancelled, fqdn);
    }
    co_return DriverSessionOutcome{std::move(result), plugin_cancelled};
}

coro::Task<DriverSessionOutcome> AsyncDriverSession::cancel_update(const std::string_view fqdn) {
    [[maybe_unused]] const bool idle = apply_commands(true);
    co_return co_await deliver_cancel(fqdn);
}

coro::Task<std::optional<DriverSessionOutcome>> AsyncDriverSession::settle_pending_step(
    const detail::AsyncStepOutcome& step, const std::string_view entry, const std::string_view fqdn) {
    if (step.status != YADDNSC_STATUS_PENDING) {
        DriverSessionResult result;
        bool plugin_cancelled = false;
        // Mark any starts emitted alongside a terminal status as discarded and
        // delivered immediately before pump_->finish() drains remaining tasks.
        [[maybe_unused]] const bool idle = apply_commands(true);
        [[maybe_unused]] const bool finished = finish_step(step, entry, result, plugin_cancelled, fqdn);
        co_return DriverSessionOutcome{std::move(result), plugin_cancelled};
    }
    if (is_cancelled()) {
        co_return co_await cancel_update(fqdn);
    }
    if (apply_commands(false)) {
        co_return DriverSessionOutcome{
            std::unexpected(detail::invalid_plugin_result(package_->descriptor().name, entry)), false};
    }
    co_return std::nullopt;
}

coro::Task<DriverSessionOutcome> AsyncDriverSession::execute_update() {
    DriverSessionResult result;
    bool plugin_cancelled = false;
    const std::string_view fqdn = std::get<domain::DriverUpdateCommand>(payload_).fqdn;

    const auto create = co_await detail::run_async_step([this] { return create_step(); });
    services_.rethrow_defect();
    if (!finish_step(create, "async create", result, plugin_cancelled, fqdn)) {
        co_return DriverSessionOutcome{std::move(result), plugin_cancelled};
    }

    const auto begin = co_await detail::run_async_step([this] { return begin_step(); });
    services_.rethrow_defect();
    if (auto settled = co_await settle_pending_step(begin, "async begin", fqdn)) {
        co_return std::move(*settled);
    }

    for (;;) {
        if (is_cancelled()) {
            co_return co_await cancel_update(fqdn);
        }

        auto completion = co_await pump_->next_completion();
        if (is_cancelled()) {
            co_return co_await cancel_update(fqdn);
        }
        if (!completion.has_value()) {
            throw std::logic_error("async HTTP pump stopped without a completion");
        }
        if (completion->defect) {
            std::rethrow_exception(completion->defect);
        }

        auto event = std::move(completion->packet);
        if (event->event().kind == YADDNSC_EVENT_HTTP_FINISHED) {
            services_.mark_delivered(event->event().op_id);
        }
        const auto resumed =
            co_await detail::run_async_step([this, event = std::move(event)] { return resume_step(*event); });
        services_.rethrow_defect();
        if (auto settled = co_await settle_pending_step(resumed, "async resume", fqdn)) {
            co_return std::move(*settled);
        }
    }
}

coro::Task<DriverSessionOutcome> AsyncDriverSession::run_update() {
    DriverSessionOutcome outcome;
    std::exception_ptr defect;
    co_await coro::with_nursery(
        [this, &outcome, &defect](coro::Nursery& group) -> coro::Task<void> {
            const auto binding = pump_->bind(group);
            try {
                outcome = co_await execute_update();
            } catch (...) {
                defect = std::current_exception();
            }
            try {
                co_await pump_->finish();
            } catch (...) {
                if (!defect) {
                    defect = std::current_exception();
                }
            }
        },
        coro::NurseryPolicy::SUPERVISOR);

    if (handle_ != nullptr) {
        co_await detail::run_async_destroy_step(package_->descriptor().name, "async destroy step did not complete",
                                                [this] { return destroy_step(); });
    }
    if (defect) {
        std::rethrow_exception(defect);
    }
    co_return outcome;
}

coro::Task<DriverSessionOutcome> AsyncDriverSession::run_validation() {
    DriverSessionOutcome outcome;
    std::exception_ptr defect;
    try {
        if (is_cancelled()) {
            outcome.plugin_cancelled = true;
        } else {
            const auto create = co_await detail::run_async_step([this] { return create_step(); });
            if (finish_step(create, "async create", outcome.result, outcome.plugin_cancelled)) {
                if (is_cancelled()) {
                    outcome.plugin_cancelled = true;
                } else {
                    const auto& driver_param_json = std::get<std::string>(payload_);
                    const yaddnsc_string param{driver_param_json.data(), driver_param_json.size()};
                    const auto validated = co_await detail::run_async_step([this, param] {
                        yaddnsc_error error{};
                        error.struct_size = static_cast<std::uint32_t>(sizeof(error));
                        const HostAsyncServicesContext::StepScope step_scope{services_,
                                                                             HostAsyncServicesContext::Phase::VALIDATE};
                        const auto status = package_->async_validate(handle_, param, error);
                        return detail::make_step_outcome(status, error);
                    });
                    [[maybe_unused]] const bool validation_finished =
                        finish_step(validated, "async validate", outcome.result, outcome.plugin_cancelled);
                }
            }
        }
    } catch (...) {
        defect = std::current_exception();
    }

    if (handle_ != nullptr) {
        co_await detail::run_async_destroy_step(package_->descriptor().name,
                                                "async validate destroy step did not complete",
                                                [this] { return destroy_step(); });
    }
    if (defect) {
        std::rethrow_exception(defect);
    }
    co_return outcome;
}

}  // namespace plugin
