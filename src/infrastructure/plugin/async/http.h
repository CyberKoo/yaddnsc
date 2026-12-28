#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_HTTP_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_HTTP_H

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <vector>

#include "coro/fwd.h"
#include "coro/task.hpp"
#include "infrastructure/http/types.h"
#include "infrastructure/plugin/async/event_packet.h"
#include "infrastructure/plugin/async/services.h"

namespace http {
class ConnectionPool;
}  // namespace http

namespace plugin {

struct AsyncHttpCompletion {
    std::uint64_t op_id{0};
    std::shared_ptr<const AsyncEventPacket> packet;
    std::exception_ptr defect;
};

/// Owns every async HTTP operation, cancellation scope and completion queue
/// entry for one async driver cycle, spawning HTTP tasks into the caller's
/// bound nursery. ABI protocol code submits commands synchronously and consumes
/// immutable completions asynchronously. Every method is loop-thread only; the
/// owning session serializes calls on that thread.
class AsyncHttpPump {
public:
    struct ApplyResult {
        std::vector<std::uint64_t> discarded;
        bool idle{true};
    };

    /// RAII binding attaching this pump to an active nursery for HTTP task
    /// admission. Must be destroyed before the nursery exits.
    class NurseryBinding {
    public:
        ~NurseryBinding() noexcept;

        NurseryBinding(const NurseryBinding&) = delete;
        NurseryBinding& operator=(const NurseryBinding&) = delete;
        NurseryBinding(NurseryBinding&&) = delete;
        NurseryBinding& operator=(NurseryBinding&&) = delete;

    private:
        friend class AsyncHttpPump;

        NurseryBinding(AsyncHttpPump& pump, coro::Nursery& group) noexcept;

        AsyncHttpPump* pump_{nullptr};
    };

    AsyncHttpPump(std::shared_ptr<const http::Options> options, std::chrono::milliseconds budget,
                  http::ConnectionPool* http_pool = nullptr);
    AsyncHttpPump(http::Options options, std::chrono::milliseconds budget, http::ConnectionPool* http_pool = nullptr);
    ~AsyncHttpPump();

    AsyncHttpPump(const AsyncHttpPump&) = delete;
    AsyncHttpPump& operator=(const AsyncHttpPump&) = delete;
    AsyncHttpPump(AsyncHttpPump&&) = delete;
    AsyncHttpPump& operator=(AsyncHttpPump&&) = delete;

    /// Bind this pump to `group` for the lifetime of the returned guard.
    [[nodiscard]] NurseryBinding bind(coro::Nursery& group) noexcept;
    /// Apply commands synchronously in submission order. STOPPING and CANCELLED
    /// still acknowledge cleanup batches but discard their starts; FINISHING
    /// and DONE reject admission.
    [[nodiscard]] ApplyResult apply(AsyncStepCommands commands, bool terminal);
    /// Latch global cancellation, cancel in-flight ops, and wake any completion
    /// consumer.
    void cancel() noexcept;
    /// Latch finishing, cancel in-flight ops, and wait until every active HTTP
    /// task has recorded its completion. Supports sequential repeated calls,
    /// but only one finish waiter at a time.
    [[nodiscard]] coro::Task<void> finish();
    /// Consume completions in order. Only one consumer may wait at a time.
    [[nodiscard]] coro::Task<std::optional<AsyncHttpCompletion>> next_completion();

private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_HTTP_H
