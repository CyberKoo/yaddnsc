//
// plugin — the worker ↔ loop bridge for host-service HTTP.
//
// A plugin entry point is synchronous C: when it calls http_exchange it must
// get an answer before it returns. The ABI call therefore runs on an offload
// worker, and this bridge carries that one request to the loop and the answer
// back:
//
//   worker (offload thread)                 loop (run() thread)
//   ----------------------                  ------------------
//   HostServicesContext::http_exchange
//     -> Bridge::exchange
//          loop.post(spawn serve)
//          future.wait_until(deadline)    serve(call)  [structured child of
//          future.get()  <---- set_value <---            the bound Nursery]
//                                            http::exchange
//
// Why a promise is allowed here (the third synchronization boundary in the
// system, after Loop::post and the pool's submit queue): the plugin C ABI is
// synchronous and may not be re-entered, so the only way to hand a result back
// across the thread boundary is to block the calling thread on shared state.
// The blocking thread is an offload worker, whose whole purpose is to block.
// Nothing else in the bridge locks, and the loop never waits on a promise: the
// promise is written on the loop and read on the worker, so the loop cannot
// deadlock against it.
//
// Cancellation and lifetime: a SyncDriverSession owns the shielded nursery
// containing joined worker work and all live/retiring HTTP children. The
// CycleRunner owns delivery and cancellation observation while the worker
// waits. Sticky session cancellation participates in loop admission, so a late
// worker publication cannot start an exchange after caller cancellation. Every
// exchange call carries a BridgeSession providing its admission nursery and
// cancellation latch.
//
// Admission uses a shared group lifetime token, checked only on the loop.
// Requests posted after group closure are rejected without dereferencing a dead
// group. Dispatch/start failures fulfil the promise instead of escaping the
// loop callback. Worker waiting uses an absolute steady-clock deadline,
// including queueing. At admission its remaining duration is translated to a
// loop-clock deadline; worker expiry requests actual exchange cancel. A manual
// loop clock does not make real workers or sockets deterministic.
// There is no slack-based assumption that loop timer processing happens first.
//

#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_BRIDGE_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_BRIDGE_H

#include <chrono>
#include <cstdint>
#include <exception>  // IWYU pragma: keep — compiled standalone as a header check, so the include must stay
#include <expected>
#include <future>
#include <memory>
#include <string>
#include <utility>  // IWYU pragma: keep — compiled standalone as a header check, so the include must stay

#include <yaddnsc/sdk/driver_abi.h>

#include "coro/cancel_slot.hpp"
#include "coro/host.h"
#include "coro/notification.hpp"  // IWYU pragma: keep — compiled standalone as a header check, so the include must stay
#include "coro/task.hpp"
#include "infrastructure/http/types.h"

namespace http {
class ConnectionPool;
}  // namespace http

namespace plugin {

/// Coarse host-service ABI result; cancellation stays a value for the worker.
/// defect preserves an unexpected host failure for the owning session instead
/// of writing it into shared delivery state.
struct BridgeError {
    yaddnsc_status code;
    std::string message;
    uint32_t retry_after_seconds = 0;
    std::exception_ptr defect{};
};

class BridgeCall;

namespace detail {
struct BridgeState;
[[nodiscard]] coro::Task<void> serve_exchange(std::shared_ptr<const BridgeState> state,
                                              std::shared_ptr<BridgeCall> call);
}  // namespace detail

/// Narrow admission and registration surface between one SyncDriverSession
/// and its bridge calls. All methods except cancelled() are loop-thread only.
class BridgeSession {
public:
    virtual ~BridgeSession() = default;

    BridgeSession(const BridgeSession&) = delete;
    BridgeSession& operator=(const BridgeSession&) = delete;
    BridgeSession(BridgeSession&&) = delete;
    BridgeSession& operator=(BridgeSession&&) = delete;

    [[nodiscard]] virtual coro::NurseryToken admission_token() const = 0;
    [[nodiscard]] virtual bool cancelled() const noexcept = 0;
    virtual void register_call(const std::shared_ptr<BridgeCall>& call) = 0;
    virtual void unregister_call(const std::shared_ptr<BridgeCall>& call) noexcept = 0;

protected:
    BridgeSession() = default;
};

/// One bridged exchange: everything the loop side needs, plus the shared cell
/// the worker waits on.
///
/// Ownership: held by std::shared_ptr; the worker, the posted spawn closure and
/// the loop-side coroutine each hold a share, so an abandoned wait never leaves
/// the loop side with a dangling promise.
/// Thread safety: `cancelled_` is atomic, url/request/worker_deadline are
/// immutable after posting, and the promise synchronizes result delivery.
/// `live_scope_` is loop-thread only.
class BridgeCall {
public:
    BridgeCall() = default;
    BridgeCall(std::string url, http::Request request, std::shared_ptr<BridgeSession> session = nullptr);

    BridgeCall(const BridgeCall&) = delete;
    BridgeCall& operator=(const BridgeCall&) = delete;
    BridgeCall(BridgeCall&&) = delete;
    BridgeCall& operator=(BridgeCall&&) = delete;

    /// Latch cancellation from any thread (atomic flag only).
    void mark_cancelled() noexcept { cancel_slot_.mark_cancelled(); }

    /// Loop-thread only: latch cancellation and cancel the active exchange
    /// scope if currently running.
    void cancel_on_loop() noexcept { cancel_slot_.cancel(); }

    [[nodiscard]] bool is_cancelled() const noexcept { return cancel_slot_.cancelled(); }

    [[nodiscard]] bool has_live_scope() const noexcept { return cancel_slot_.bound(); }

    /// Test/direct-call helpers for driving `detail::serve_exchange` directly.
    void set_worker_deadline(const std::chrono::steady_clock::time_point deadline) noexcept {
        worker_deadline_ = deadline;
    }

    [[nodiscard]] std::future<std::expected<http::Response, BridgeError>> get_future() { return promise_.get_future(); }

private:
    friend class Bridge;
    friend coro::Task<void> detail::serve_exchange(std::shared_ptr<const detail::BridgeState> state,
                                                   std::shared_ptr<BridgeCall> call);

    std::shared_ptr<BridgeSession> session_;
    std::string url_;
    http::Request request_;
    std::promise<std::expected<http::Response, BridgeError>> promise_;
    coro::CancelSlot cancel_slot_;
    std::chrono::steady_clock::time_point worker_deadline_{};
};

namespace detail {

/// Immutable block shared by every exchange a Bridge starts.
///
/// Ownership: shared_ptr; this is what lets the loop-side coroutine outlive the
/// Bridge object, because it copies nothing from the (borrowed) Bridge after
/// spawn.
struct BridgeState {
    using SteadyNowFn = std::chrono::steady_clock::time_point (*)() noexcept;

    std::shared_ptr<const http::Options> options;
    std::chrono::milliseconds wait_budget{0};
    SteadyNowFn steady_now = &std::chrono::steady_clock::now;
    http::ConnectionPool* http_pool{nullptr};
};

/// Loop side: perform the exchange and fulfil the promise on every path.
///
/// Ownership: takes a share of the state and of the call. The guard fulfils the
/// promise even when this coroutine is cancelled or reaped, so the worker never
/// blocks past the promise.
/// Failure: BridgeError carries an ABI status: cancellation is CANCELLED,
/// timeout / transport failure is NETWORK_ERROR, and defects are INTERNAL_ERROR.
/// All paths fulfil the promise so the synchronous worker can finish.
/// Thread safety: loop thread only.
[[nodiscard]] coro::Task<void> serve_exchange(std::shared_ptr<const BridgeState> state,
                                              std::shared_ptr<BridgeCall> call);

}  // namespace detail

/// Carries host-service HTTP requests from a worker to the loop.
///
/// Ownership: holds a narrow LoopPoster (no full Loop access) and immutable
/// HTTP policy state; admission nursery ownership lives on each call's
/// BridgeSession. Stateless across cycles, so one Bridge is shared across
/// all sync sessions created by one DriverGateway.
/// Failure: BridgeError carries the existing ABI status. A cancelled
/// call/closed nursery is CANCELLED; deadline expiry or recoverable HTTP failure
/// is NETWORK_ERROR. Defects are INTERNAL_ERROR.
/// Thread safety: exchange() may be called from any worker thread; the loop-side
/// coroutine and the nursery are loop-thread only.
class Bridge {
public:
    /// @param poster        Loop posting handle (acquired via coro::loop_poster).
    /// @param options       Shared immutable HTTP policy for the loop-side exchange.
    /// @param wait_budget   Real-time budget for admission and I/O. The loop
    ///                      translates the remaining budget to its own clock;
    ///                      worker expiry cancels the loop-side request.
    /// @param http_pool     Optional borrowed connection pool (must outlive every call).
    Bridge(coro::LoopPoster poster, std::shared_ptr<const http::Options> options, std::chrono::milliseconds wait_budget,
           http::ConnectionPool* http_pool = nullptr);

    /// Convenience overload wrapping value HTTP options for standalone callers.
    Bridge(coro::LoopPoster poster, http::Options options, std::chrono::milliseconds wait_budget,
           http::ConnectionPool* http_pool = nullptr);

    ~Bridge();

    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;
    Bridge(Bridge&&) = delete;
    Bridge& operator=(Bridge&&) = delete;

    /// Worker side: run `call` on the loop and return its answer. Blocks the
    /// calling thread; may be called from any thread. `call` must be non-null
    /// and carry a live `BridgeSession`.
    [[nodiscard]] std::expected<http::Response, BridgeError> exchange(std::shared_ptr<BridgeCall> call);

    /// Abort the in-flight loop-side exchange of `call`, if any. Idempotent;
    /// safe to call from any thread.
    void cancel(std::shared_ptr<BridgeCall> call) noexcept;

private:
    coro::LoopPoster poster_;
    std::shared_ptr<const detail::BridgeState> state_;
};

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_SYNC_BRIDGE_H
