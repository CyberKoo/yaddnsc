#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_HTTP_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_HTTP_H

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <vector>

#include "coro/task.hpp"
#include "infrastructure/http/types.h"
#include "infrastructure/plugin/async/event_packet.h"
#include "infrastructure/plugin/async/services.h"

namespace plugin {

struct AsyncHttpCompletion {
    std::uint64_t op_id{0};
    std::shared_ptr<const AsyncEventPacket> packet;
    std::exception_ptr defect;
};

/// Actor owning every async HTTP operation, cancellation scope and completion
/// queue entry. ABI protocol code submits commands and consumes events; HTTP
/// tasks only publish immutable completions back to this actor. Every method is
/// loop-thread only; the owning session serializes calls on that thread.
class AsyncHttpPump {
public:
    struct ApplyResult {
        std::vector<std::uint64_t> discarded;
        bool idle{true};
    };

    AsyncHttpPump(std::shared_ptr<const http::Options> options, std::chrono::milliseconds budget);
    AsyncHttpPump(http::Options options, std::chrono::milliseconds budget);
    ~AsyncHttpPump();

    AsyncHttpPump(const AsyncHttpPump&) = delete;
    AsyncHttpPump& operator=(const AsyncHttpPump&) = delete;
    AsyncHttpPump(AsyncHttpPump&&) = delete;
    AsyncHttpPump& operator=(AsyncHttpPump&&) = delete;

    /// Start the actor once and keep this task joined in the owning nursery for
    /// the pump's whole lifetime. A retired run task must not be restarted.
    [[nodiscard]] coro::Task<void> run();
    /// Queue commands in submission order. STOPPING still acknowledges cleanup
    /// batches but discards their starts; FINISHING and DONE reject admission.
    [[nodiscard]] coro::Task<ApplyResult> apply(AsyncStepCommands commands, bool terminal);
    /// Latch global cancellation and wake the actor and completion consumer.
    void cancel() noexcept;
    /// Latch finishing and wait for the actor to join its HTTP nursery. Supports
    /// sequential repeated calls, but only one finish waiter at a time.
    [[nodiscard]] coro::Task<void> finish();
    /// Consume completions in order. Only one consumer may wait at a time.
    [[nodiscard]] coro::Task<std::optional<AsyncHttpCompletion>> next_completion();

private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_HTTP_H
