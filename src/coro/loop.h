//
// Coroutine runtime — the loop.
//
// One loop, running on the thread that called coro::run(). It coordinates a
// poll() reactor, a timer heap, an ExecutionScheduler, a cross-thread inbox,
// and an offload dispatcher. Every coroutine resumption goes through the ready
// queue (axiom 4), and started frames are destroyed only by the reap
// transaction.
//

#ifndef YADDNSC_CORO_LOOP_H
#define YADDNSC_CORO_LOOP_H

#include <cstddef>
#include <functional>
#include <memory>

#include "coro/clock.h"
#include "coro/detail/execution_scheduler.h"
#include "coro/detail/inbox.h"
#include "coro/detail/loop_tracer.h"
#include "coro/detail/offload_dispatcher.h"
#include "coro/detail/timer_heap.h"
#include "coro/time.h"

namespace coro {
namespace detail {
class FdEntry;
class TimerNode;
struct LoopAccess;
struct OffloadAdmission;
struct InboxNode;
class PollReactor;
}  // namespace detail

/// The single-threaded event loop plus its cross-thread ingress.
///
/// Thread safety: every member except post()/post_node() is loop-thread only.
/// post() and post_node() are the only cross-thread entry points.
class Loop {
public:
    /// Observer callback for loop trace events.
    ///
    /// Invoked on the loop thread, synchronously with the event it observes.
    /// The message is valid only for the duration of the call; copy it to
    /// retain it. Must not throw and must never block, post back into the
    /// loop, or destroy the loop.
    using TraceSink = void (*)(void* context, std::string_view message, const std::source_location& where) noexcept;

    /// Uses an internal SystemClock as the time source.
    Loop();

    /// Borrows `clock` as the time source; the clock must outlive the loop.
    explicit Loop(Clock& clock);

    /// Precondition: the loop is not running and no execution or offload
    /// admission waiter is still live; a violation terminates in production
    /// (assertion in Debug). Joins the offload workers before teardown.
    ~Loop() noexcept;

    Loop(const Loop&) = delete;
    Loop& operator=(const Loop&) = delete;

    /// Current time on the loop's clock.
    [[nodiscard]] TimePoint now() const noexcept { return clock_->now(); }

    /// Enqueue `fn` to run on the loop thread. Thread-safe.
    ///
    /// This is the cross-thread entry point: closures are drained in the
    /// order they were observed, never inline in the caller. May throw
    /// std::bad_alloc when enqueuing allocates. The loop must outlive every
    /// post; a closure posted after the final run() is never executed.
    void post(std::function<void()> fn);

    /// Install the trace observer; a null sink disables tracing.
    ///
    /// The sink and `context` stay in use until replaced or the loop is
    /// destroyed, so both must remain valid for that long. Loop thread only.
    void set_trace_sink(TraceSink sink, void* context) noexcept;

    /// The configured offload worker count.
    [[nodiscard]] unsigned offload_workers() const noexcept;

    /// The default worker count: hardware concurrency clamped into [2, 4].
    [[nodiscard]] static unsigned default_offload_workers() noexcept;

    /// Set the offload worker count, clamped to at least one.
    ///
    /// Precondition: no offload has been admitted yet; the worker pool is
    /// created lazily on first use and a later change terminates in
    /// production (assertion in Debug).
    void set_offload_workers(unsigned workers) noexcept;

private:
    friend struct detail::LoopAccess;
    friend void detail::schedule_execution(Loop& loop, detail::ExecutionRecord& record) noexcept;
    friend void detail::mark_execution_terminal(Loop& loop, detail::ExecutionRecord& record) noexcept;
    friend void detail::register_execution(Loop& loop, detail::ExecutionRecord& record) noexcept;

    void run();
    [[nodiscard]] bool session_complete() const noexcept;

    void schedule(detail::ExecutionRecord& record) noexcept { scheduler_.schedule(record); }

    void mark_terminal(detail::ExecutionRecord& record) noexcept { scheduler_.mark_terminal(record); }

    void register_execution(detail::ExecutionRecord& record) noexcept { scheduler_.register_execution(record); }

    void admit_offload(detail::OffloadAdmission& admission);
    void cancel_offload(detail::OffloadAdmission& admission) noexcept;

    void add_timer(detail::TimerNode& timer, TimePoint deadline, void (*action)(void*) noexcept, void* context);
    void remove_timer(detail::TimerNode& timer) noexcept;

    void add_fd(detail::FdEntry& entry);
    void remove_fd(detail::FdEntry& entry) noexcept;

    std::size_t drain_ready();

    void process_inbox() {
        if (!inbox_.empty_relaxed()) {
            drain_inbox();
        }
    }

    void drain_inbox();
    void fire_timers(TimePoint now) noexcept;
    [[nodiscard]] int poll_timeout_ms();
    [[nodiscard]] int poll_error() const noexcept;

    void post_node(detail::InboxNode& node) noexcept;
    void wake() noexcept;
    static void wake_callback(void* context) noexcept;

    Clock* clock_ = nullptr;
    SystemClock system_clock_{};
    detail::LoopTracer tracer_{};

    detail::ExecutionScheduler scheduler_{};
    bool running_ = false;
    std::size_t frames_since_poll_ = 0;

    detail::TimerHeap timers_{};
    detail::CrossThreadInbox inbox_{};
    std::unique_ptr<detail::PollReactor> reactor_;
    detail::OffloadDispatcher offload_;
};

}  // namespace coro

#endif  // YADDNSC_CORO_LOOP_H
