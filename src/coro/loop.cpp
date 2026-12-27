//
// Coroutine runtime — loop coordinator implementation.
//

#include "loop.h"

#include <cassert>
#include <chrono>
#include <climits>
#include <exception>
#include <functional>
#include <memory>
#include <source_location>
#include <utility>

#include "coro/detail/execution_record.hpp"
#include "coro/detail/poll_reactor.h"
#include "coro/detail/time_math.hpp"
#include "coro/detail/timer_node.h"
#include "coro/detail/wait_operation.hpp"

namespace coro {

namespace {

/// Frames drained between post-drain poll(0) scans while the ready queue keeps
/// re-filling itself; bounds I/O latency during compute-heavy stretches.
constexpr std::size_t DRAIN_POLL_FRAME_BUDGET = 64;

}  // namespace

namespace detail {

void schedule_execution(Loop& loop, ExecutionRecord& record) noexcept {
    loop.schedule(record);
}

void mark_execution_terminal(Loop& loop, ExecutionRecord& record) noexcept {
    loop.mark_terminal(record);
}

void register_execution(Loop& loop, ExecutionRecord& record) noexcept {
    loop.register_execution(record);
}

void schedule_resume(ExecutionRecord& record) noexcept {
    schedule_execution(*record.loop(), record);
}

}  // namespace detail

Loop::Loop()
    : clock_(&system_clock_), reactor_(std::make_unique<detail::PollReactor>(tracer_.poll_events())),
      offload_(&Loop::wake_callback, this, tracer_.offload_events()) {}

Loop::Loop(Clock& clock)
    : clock_(&clock), reactor_(std::make_unique<detail::PollReactor>(tracer_.poll_events())),
      offload_(&Loop::wake_callback, this, tracer_.offload_events()) {}

Loop::~Loop() noexcept {
    assert(!running_ && !scheduler_.reaping() && "destroying loop during dispatch or retirement");
    if (running_ || scheduler_.reaping()) {
        std::terminate();
    }
    assert(offload_.queue_empty() && "destroying loop with live admission waiters");
    if (!offload_.queue_empty()) {
        std::terminate();
    }
    assert(scheduler_.empty() && "destroying loop with live executions");
    if (!scheduler_.empty()) {
        std::terminate();
    }
    // Workers may still post after their awaits were cancelled. Join while
    // both the inbox and the reactor wake pipe are alive.
    offload_.join();
    inbox_.dispose_orphans();
    if (reactor_) {
        reactor_->shutdown(std::source_location::current());
    }
    reactor_.reset();
}

void Loop::wake() noexcept {
    if (reactor_) {
        reactor_->wake();
    }
}

void Loop::wake_callback(void* context) noexcept {
    static_cast<Loop*>(context)->wake();
}

std::size_t Loop::drain_ready() {
    const std::size_t resumed = scheduler_.drain_ready();
    tracer_.ready_drained(resumed);
    return resumed;
}

bool Loop::session_complete() const noexcept {
    return scheduler_.empty() && offload_.idle() && inbox_.empty_acquire();
}

void Loop::post(std::function<void()> fn) {
    inbox_.push_closure(std::move(fn));
    wake();
}

void Loop::post_node(detail::InboxNode& node) noexcept {
    inbox_.push_node(node);
    wake();
}

void Loop::drain_inbox() {
    const detail::InboxBatch batch = inbox_.take_fifo();
    if (batch.count != 0) {
        tracer_.inbox_batch(batch.count);
    }
    detail::CrossThreadInbox::dispatch_fifo(batch.head);
}

void Loop::admit_offload(detail::OffloadAdmission& admission) {
    offload_.admit(admission);
}

void Loop::cancel_offload(detail::OffloadAdmission& admission) noexcept {
    offload_.cancel(admission);
}

unsigned Loop::offload_workers() const noexcept {
    return offload_.workers();
}

unsigned Loop::default_offload_workers() noexcept {
    return detail::OffloadDispatcher::default_workers();
}

void Loop::set_offload_workers(unsigned workers) noexcept {
    offload_.set_workers(workers);
}

void Loop::set_trace_sink(TraceSink sink, void* context) noexcept {
    tracer_.set_sink(sink, context);
}

void Loop::add_timer(detail::TimerNode& timer, TimePoint deadline, void (*action)(void*) noexcept, void* context) {
    timers_.add(timer, deadline, action, context);
    tracer_.timer_armed(&timer, detail::saturated_difference(deadline, now()));
}

void Loop::remove_timer(detail::TimerNode& timer) noexcept {
    if (timers_.remove(timer)) {
        tracer_.timer_disarmed(&timer);
    }
}

void Loop::fire_timers(const TimePoint now) noexcept {
    while (detail::TimerNode* due = timers_.pop_due(now)) {
        tracer_.timer_fired(due);
        if (due->action != nullptr) {
            due->action(due->context);
        }
    }
}

void Loop::add_fd(detail::FdEntry& entry) {
    reactor_->add_fd(entry, std::source_location::current());
}

void Loop::remove_fd(detail::FdEntry& entry) noexcept {
    static_cast<void>(reactor_->remove_fd(entry, std::source_location::current()));
}

int Loop::poll_error() const noexcept {
    return reactor_->poll_error();
}

void Loop::run() {
    assert(!running_ && !scheduler_.reaping() && "recursive loop advance");
    if (running_ || scheduler_.reaping()) {
        std::terminate();
    }
    running_ = true;

    struct ResetRunning {
        bool& running;

        explicit ResetRunning(bool& flag) noexcept : running(flag) {}

        ResetRunning(const ResetRunning&) = delete;
        ResetRunning& operator=(const ResetRunning&) = delete;
        ResetRunning(ResetRunning&&) = delete;
        ResetRunning& operator=(ResetRunning&&) = delete;

        ~ResetRunning() noexcept { running = false; }
    } reset{running_};

    assert(!reactor_->empty() && "loop self-pipe unavailable: nothing could ever wake the loop");
    tracer_.run_started();
    while (!session_complete()) {
        process_inbox();
        if (!offload_.queue_empty()) {
            offload_.dispatch();
        }
        if (!timers_.empty()) {
            fire_timers(clock_->now());
        }
        if (session_complete()) {
            break;
        }
        if (scheduler_.has_ready()) {
            frames_since_poll_ += drain_ready();
            if (frames_since_poll_ >= DRAIN_POLL_FRAME_BUDGET || reactor_->table_changed()) {
                frames_since_poll_ = 0;
                reactor_->poll_once(0);
            }
            continue;
        }
        if (scheduler_.has_reap_candidates()) {
            scheduler_.reap();
            continue;
        }
        // A coroutine that just ran may have produced loopback socket or pipe
        // readiness without modifying the fd table. Probe non-blockingly before
        // poll_timeout_ms() advances a virtual clock past already-ready I/O.
        if (frames_since_poll_ > 0 && reactor_->has_user_fds() && !timers_.empty()) {
            frames_since_poll_ = 0;
            reactor_->poll_once(0);
            if (scheduler_.has_ready() || !inbox_.empty_relaxed()) {
                continue;
            }
        }
        reactor_->poll_once(poll_timeout_ms());
    }
    tracer_.run_finished();
}

int Loop::poll_timeout_ms() {
    if (scheduler_.has_ready()) {
        return 0;
    }
    if (!inbox_.empty_relaxed()) {
        return 0;
    }
    detail::TimerNode* next = timers_.min();
    if (next == nullptr) {
        return -1;
    }
    clock_->jump_to(next->deadline);
    const Duration remaining = detail::saturated_difference(next->deadline, clock_->now());
    if (remaining <= Duration::zero()) {
        return 0;
    }
    constexpr auto MAX_POLL_MS = std::chrono::milliseconds{INT_MAX};
    if (remaining >= MAX_POLL_MS) {
        return INT_MAX;
    }
    return static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(remaining).count());
}

}  // namespace coro
