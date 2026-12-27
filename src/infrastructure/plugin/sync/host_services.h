//
// plugin — the per-call Host Services table over the coroutine bridge.
//

#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_HOST_SERVICES_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_HOST_SERVICES_H

#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <yaddnsc/sdk/driver_abi.h>

#include "infrastructure/plugin/sync/bridge.h"  // IWYU pragma: keep — compiled standalone as a header check, so the include must stay

namespace logging {
class ExternalLogger;
}  // namespace logging

namespace plugin {

/// HostServicesContext — the per-update state behind yaddnsc_host_services,
/// re-expressed over the coroutine bridge.
///
/// One context is constructed on the offload worker for every ABI cycle and
/// bound to the Bridge and the logger. Cancellation is observed through the
/// owning session's atomic latch. The context owns the response arena: every
/// string and header array a plugin may borrow stays valid until the cycle
/// returns, across multiple exchanges (the ABI memory rules).
///
/// @note Single-threaded: one context serves exactly one ABI cycle, and the
///       whole cycle runs on one offload worker.
class HostServicesContext {
public:
    /// @param bridge Host-service HTTP bridge, owned by the SyncDriverSession.
    /// @param logger Log port receiving plugin log records.
    /// @param session Per-session cancellation and bridge registration state.
    HostServicesContext(Bridge& bridge, const logging::ExternalLogger& logger, std::shared_ptr<BridgeSession> session);

    /// Nullable bridge overload for validation-only cycles where HTTP is
    /// disallowed by phase.
    HostServicesContext(Bridge* bridge, const logging::ExternalLogger& logger, std::shared_ptr<BridgeSession> session);

    HostServicesContext(const HostServicesContext&) = delete;
    HostServicesContext& operator=(const HostServicesContext&) = delete;
    HostServicesContext(HostServicesContext&&) = delete;
    HostServicesContext& operator=(HostServicesContext&&) = delete;

    /// Build the services table bound to this context. The returned table
    /// copies no state; it must not outlive the context.
    ///
    [[nodiscard]] yaddnsc_host_services make_services() noexcept {
        return yaddnsc_host_services{
            .struct_size = static_cast<uint32_t>(sizeof(yaddnsc_host_services)),
            .abi_major = YADDNSC_DRIVER_ABI_MAJOR,
            .abi_minor = YADDNSC_DRIVER_ABI_MINOR,
            .context = this,
            .log = &log_entry,
            .http_exchange = &http_exchange_entry,
            .is_cancelled = &is_cancelled_entry,
        };
    }

    /// ABI 1.1 table: the same callbacks plus the optional log-level query.
    /// The returned container must stay alive for create through destroy;
    /// callers pass `&table.base` to the unchanged create() entry point.
    [[nodiscard]] yaddnsc_host_services_v1_1 make_services_v1_1() noexcept {
        return yaddnsc_host_services_v1_1{
            .base =
                {
                    .struct_size = static_cast<uint32_t>(sizeof(yaddnsc_host_services_v1_1)),
                    .abi_major = YADDNSC_DRIVER_ABI_MAJOR,
                    .abi_minor = YADDNSC_DRIVER_ABI_MINOR,
                    .context = this,
                    .log = &log_entry,
                    .http_exchange = &http_exchange_entry,
                    .is_cancelled = &is_cancelled_entry,
                },
            .log_enabled = &log_enabled_entry,
        };
    }

    enum class Phase { CREATE, UPDATE, VALIDATE, DESTROY };

    /// Only the worker running this cycle changes its phase. Saved copies of
    /// the service table observe the same phase through their context pointer.
    void set_phase(Phase phase) noexcept { phase_ = phase; }

    /// 0 while this cycle is active; non-zero once it was cancelled (either the
    /// caller or root scope cancelled it). Operation timeouts remain separate.
    [[nodiscard]] std::int32_t is_cancelled() const noexcept {
        return session_ != nullptr && session_->cancelled() ? 1 : 0;
    }

    /// Preserve a host defect inside this worker until the plugin entry has
    /// returned and its handle can be destroyed safely.
    void record_defect(std::exception_ptr defect) noexcept {
        if (!defect_) {
            defect_ = std::move(defect);
        }
    }

    void rethrow_defect() const {
        if (defect_) {
            std::rethrow_exception(defect_);
        }
    }

private:
    /// Trampoline bodies (called through the C function pointers above).
    void log(yaddnsc_log_level level, yaddnsc_string message, const yaddnsc_source_location* location);
    yaddnsc_status http_exchange(const yaddnsc_http_request& request, yaddnsc_http_response* out_response,
                                 yaddnsc_error* out_error);

    /// Arena-owning copy of a string; the returned view stays valid until the
    /// context is destroyed.
    [[nodiscard]] std::string_view arena_copy(std::string_view value);

    /// Move an owned string into the arena without copying.
    [[nodiscard]] std::string_view arena_store(std::string value);

    static void log_entry(void* context, yaddnsc_log_level level, yaddnsc_string message,
                          const yaddnsc_source_location* location) noexcept;

    /// ABI 1.1 best-effort level query: 0 disables, non-zero allows. A defect
    /// falls back to 1 so a broken query never drops a log record.
    static std::int32_t log_enabled_entry(void* context, yaddnsc_log_level level) noexcept;

    static yaddnsc_status http_exchange_entry(void* context, const yaddnsc_http_request* request,
                                              yaddnsc_http_response* out_response, yaddnsc_error* out_error) noexcept;

    static std::int32_t is_cancelled_entry(void* context) noexcept {
        return context == nullptr ? 0 : static_cast<HostServicesContext*>(context)->is_cancelled();
    }

    Phase phase_ = Phase::CREATE;
    Bridge* bridge_;
    const logging::ExternalLogger& logger_;
    std::shared_ptr<BridgeSession> session_;
    std::exception_ptr defect_;

    // Arenas — std::deque never invalidates references on push_back.
    std::deque<std::string> string_arena_;
    std::deque<http::Response> response_arena_;
    std::deque<std::vector<yaddnsc_http_header>> header_array_arena_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_HOST_SERVICES_H
