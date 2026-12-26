// Coroutine runtime — the scope combinator body.
//
// One coroutine serves all four public combinators: they differ only in which
// ScopeSpec fields they set, and the shielded flag is what separates
// non_cancellable() from a plain child scope. scope.hpp includes this header so
// the template definition is available at instantiation. This header includes
// scope_outcome.hpp for the public result it builds, not scope.hpp, keeping the
// include graph acyclic.
#ifndef YADDNSC_CORO_DETAIL_SCOPE_RUNNER_HPP
#define YADDNSC_CORO_DETAIL_SCOPE_RUNNER_HPP

#include <exception>
#include <type_traits>
#include <utility>

#include "coro/cancel_scope.h"
#include "coro/detail/access.h"
#include "coro/detail/context_awaitables.hpp"
#include "coro/detail/result_box.hpp"
#include "coro/detail/task_promise.hpp"
#include "coro/detail/time_math.hpp"
#include "coro/detail/timer_node.h"
#include "coro/loop.h"
#include "coro/scope_outcome.hpp"
#include "coro/task.hpp"

namespace coro::detail {

/// Result type produced by a combinator body: `fn(scope)` returns Task<T>.
template<typename Fn>
using BodyResult = typename std::invoke_result_t<Fn&, CancelScope&>::ValueType;

/// What a combinator asks run_scoped() to set up.
struct ScopeSpec {
    bool use_timeout = false;
    bool use_deadline = false;
    Duration timeout{};
    TimePoint deadline{};
    /// Shielded scopes ignore ancestor cancellation (non_cancellable).
    bool shielded = false;
    /// Optional non-throwing bind/unbind hook armed around the scope lifetime.
    void* bind_context = nullptr;
    void (*on_enter)(void*, CancelScope&) noexcept = nullptr;
    void (*on_exit)(void*) noexcept = nullptr;
};

/// Runs `fn`'s body in a fresh child scope and reports how it ended.
///
/// Lifetime: the scope and the timer live in this coroutine's frame, which
/// outlives the body because the body is joined before the outcome is built;
/// the body's awaits therefore always have a valid scope to park on.
template<typename Fn>
Task<ScopeOutcome<BodyResult<Fn>>> run_scoped(Fn fn, ScopeSpec spec) {
    using R = BodyResult<Fn>;
    auto& execution = co_await CurrentRecord{};
    Loop& loop = *execution.loop();
    CancelScope scope{ScopeAccess::construct_key(), execution.scope(), spec.shielded};

    struct ScopeBindGuard {
        void* context;
        void (*on_exit)(void*) noexcept;

        ScopeBindGuard(const ScopeSpec& active_spec, CancelScope& active_scope) noexcept
            : context(active_spec.bind_context), on_exit(active_spec.on_exit) {
            if (active_spec.on_enter != nullptr) {
                active_spec.on_enter(context, active_scope);
            }
        }

        ~ScopeBindGuard() noexcept {
            if (on_exit != nullptr) {
                on_exit(context);
            }
        }

        ScopeBindGuard(const ScopeBindGuard&) = delete;
        ScopeBindGuard& operator=(const ScopeBindGuard&) = delete;
    };

    const ScopeBindGuard bind_guard{spec, scope};

    TimerNode timer{};
    const bool absorb_timeout_only = spec.use_timeout || spec.use_deadline;
    if (absorb_timeout_only) {
        const TimePoint deadline = spec.use_deadline ? spec.deadline : saturated_deadline(loop.now(), spec.timeout);
        LoopAccess::add_timer(loop, timer, deadline, &ScopeAccess::timeout_action, &scope);
    }

    ResultBox<R> box;
    std::exception_ptr error;
    {
        try {
            Task<R> body = fn(scope);
            if constexpr (std::is_void_v<R>) {
                co_await TaskAccess::await_in_scope(body, loop, scope);
            } else {
                box.value.emplace(co_await TaskAccess::await_in_scope(body, loop, scope));
            }
        } catch (...) {
            // Capture so the timer is always removed before finalize_scope_exit
            // rethrows defects/unabsorbed cancellation or absorbs our own.
            error = std::current_exception();
        }
    }
    LoopAccess::remove_timer(loop, timer);

    ScopeOutcome<R> outcome;
    outcome.timed_out = scope.timed_out();
    outcome.cancelled = scope.cancelled();
    const bool cancelled = finalize_scope_exit(scope, error, absorb_timeout_only);
    if constexpr (std::is_void_v<R>) {
        outcome.completed = !cancelled;
    } else {
        if (!cancelled) {
            outcome.value.emplace(std::move(*box.value));
        }
    }
    co_return outcome;
}

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_SCOPE_RUNNER_HPP
