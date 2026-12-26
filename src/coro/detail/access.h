// Coroutine runtime — internal runtime-only access gates for Loop and CancelScope.
#ifndef YADDNSC_CORO_DETAIL_ACCESS_H
#define YADDNSC_CORO_DETAIL_ACCESS_H

#include <cassert>
#include <exception>

#include "coro/cancel_scope.h"
#include "coro/cancelled.h"
#include "coro/detail/execution_record.hpp"
#include "coro/detail/fd_entry.h"
#include "coro/detail/inbox_node.h"
#include "coro/detail/promise_base.h"
#include "coro/detail/timer_node.h"
#include "coro/detail/wait_operation.hpp"
#include "coro/loop.h"

namespace coro::detail {

/// Passkey restricting CancelScope construction to runtime internals and
/// white-box tests; application code always borrows scopes.
struct ScopeConstructKey {
private:
    friend struct ScopeAccess;
    constexpr ScopeConstructKey() noexcept = default;
};

/// Runtime-only access to Loop scheduling, session execution, and registrations.
struct LoopAccess {
    static void run(Loop& loop) { loop.run(); }

    [[nodiscard]] static bool session_complete(const Loop& loop) noexcept { return loop.session_complete(); }

    static void schedule(Loop& loop, ExecutionRecord& record) noexcept { loop.schedule(record); }

    static void mark_terminal(Loop& loop, ExecutionRecord& record) noexcept { loop.mark_terminal(record); }

    static void register_execution(Loop& loop, ExecutionRecord& record) noexcept { loop.register_execution(record); }

    static void add_timer(Loop& loop, TimerNode& timer, TimePoint deadline, void (*action)(void*) noexcept,
                          void* context) {
        loop.add_timer(timer, deadline, action, context);
    }

    static void remove_timer(Loop& loop, TimerNode& timer) noexcept { loop.remove_timer(timer); }

    static void add_fd(Loop& loop, FdEntry& entry) { loop.add_fd(entry); }

    static void remove_fd(Loop& loop, FdEntry& entry) noexcept { loop.remove_fd(entry); }

    [[nodiscard]] static int poll_error(const Loop& loop) noexcept { return loop.poll_error(); }

    static void admit_offload(Loop& loop, OffloadAdmission& admission) { loop.admit_offload(admission); }

    static void cancel_offload(Loop& loop, OffloadAdmission& admission) noexcept { loop.cancel_offload(admission); }

    static void post_node(Loop& loop, InboxNode& node) noexcept { loop.post_node(node); }
};

/// Runtime-only access to CancelScope construction, absorption, and deadline action.
struct ScopeAccess {
    [[nodiscard]] static constexpr ScopeConstructKey construct_key() noexcept { return {}; }

    [[nodiscard]] static bool absorbs(const CancelScope& scope, const Cancelled& error) noexcept {
        return scope.absorbs(error);
    }

    [[noreturn]] static void rethrow_unabsorbed(const CancelScope& scope, const Cancelled& error) {
        scope.rethrow_unabsorbed(error);
    }

    static void timeout_action(void* context) noexcept {
        static_cast<CancelScope*>(context)->cancel(CancelCause::TIMEOUT);
    }
};

/// Finalize a scope's exit: rethrow defects and unabsorbed cancellations;
/// return true when `scope` absorbed its own cancellation (or timeout only
/// when `absorb_timeout_only` is set).
[[nodiscard]] inline bool finalize_scope_exit(const CancelScope& scope, const std::exception_ptr& error,
                                              const bool absorb_timeout_only = false) {
    try {
        if (error != nullptr) {
            std::rethrow_exception(error);
        }
        scope.throw_if_cancelled();
        return false;
    } catch (const Cancelled& cancellation) {
        const bool absorbed = ScopeAccess::absorbs(scope, cancellation) && (!absorb_timeout_only || scope.timed_out());
        if (!absorbed) {
            ScopeAccess::rethrow_unabsorbed(scope, cancellation);
        }
        return true;
    }
}

/// Resumes a parked frame through the loop's ready queue.
inline void wake(PromiseBase& frame) noexcept {
    assert(frame.exec != nullptr && "waking a frame that was never started");
    if (frame.exec == nullptr) {
        return;
    }
    schedule_resume(*frame.exec);
}

inline void wake(ExecutionRecord& record) noexcept {
    schedule_resume(record);
}

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_ACCESS_H
