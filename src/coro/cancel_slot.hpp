//
// Coroutine runtime — reusable external cancellation slot.
//
// Encapsulates the "latch cancellation from any thread, bind the active
// CancelScope on the loop thread with RAII cleanup, and honour early
// cancellation atomically" pattern without exposing raw CancelScope pointers.
//

#ifndef YADDNSC_CORO_CANCEL_SLOT_HPP
#define YADDNSC_CORO_CANCEL_SLOT_HPP

#include <atomic>
#include <type_traits>
#include <utility>

#include <concepts>

#include "coro/cancel_scope.h"
#include "coro/scope.hpp"
#include "coro/scope_outcome.hpp"
#include "coro/task.hpp"

namespace coro {

/// Single-operation cancellation slot binding an external cancel signal to an
/// active `CancelScope`.
///
/// Thread safety:
/// - `mark_cancelled()` and `cancelled()` are safe from any thread.
/// - `cancel()`, `bound()`, `bind()`, and `run()` are loop-thread only.
class CancelSlot {
public:
    /// RAII binding of a `CancelScope` to this slot. Clears the pointer before
    /// the scope exits and cancels immediately if the slot is already latched.
    class Bind {
    public:
        /// Empty binding; nothing is detached when it expires.
        Bind() noexcept = default;

        /// Bind `scope` to `slot` and cancel it immediately when the slot is
        /// already latched.
        Bind(CancelSlot& slot, CancelScope& scope) noexcept : slot_(&slot) {
            slot_->scope_ = &scope;
            if (slot_->cancelled()) {
                scope.cancel();
            }
        }

        Bind(Bind&& other) noexcept : slot_(std::exchange(other.slot_, nullptr)) {}

        Bind& operator=(Bind&& other) noexcept {
            if (this != &other) {
                reset();
                slot_ = std::exchange(other.slot_, nullptr);
            }
            return *this;
        }

        ~Bind() noexcept { reset(); }

        /// Detach the scope from the slot early. Idempotent.
        void reset() noexcept {
            if (slot_ != nullptr) {
                slot_->scope_ = nullptr;
                slot_ = nullptr;
            }
        }

        Bind(const Bind&) = delete;
        Bind& operator=(const Bind&) = delete;

    private:
        CancelSlot* slot_{nullptr};
    };

    CancelSlot() = default;
    CancelSlot(const CancelSlot&) = delete;
    CancelSlot& operator=(const CancelSlot&) = delete;
    CancelSlot(CancelSlot&&) = delete;
    CancelSlot& operator=(CancelSlot&&) = delete;

    /// Latch cancellation from any thread without touching the loop-owned scope.
    void mark_cancelled() noexcept { cancelled_.store(true, std::memory_order_release); }

    /// Loop-thread only: latch cancellation and cancel any currently bound scope.
    void cancel() noexcept {
        cancelled_.store(true, std::memory_order_release);
        if (scope_ != nullptr) {
            scope_->cancel();
        }
    }

    /// True once cancellation has been latched.
    [[nodiscard]] bool cancelled() const noexcept { return cancelled_.load(std::memory_order_acquire); }

    /// Loop-thread only: true while a scope is actively bound to this slot.
    [[nodiscard]] bool bound() const noexcept { return scope_ != nullptr; }

    /// Loop-thread only: bind `scope` for the lifetime of the returned guard.
    [[nodiscard]] Bind bind(CancelScope& scope) noexcept { return Bind{*this, scope}; }

    /// Run a callable `fn(CancelScope&)` inside a child scope bound to this slot.
    /// Any prior cancellation cancels the scope before `fn` runs.
    template<typename Fn>
        requires std::invocable<Fn&, CancelScope&>
    [[nodiscard]] auto run(Fn fn) -> Task<ScopeOutcome<typename std::invoke_result_t<Fn&, CancelScope&>::ValueType>> {
        using Result = typename std::invoke_result_t<Fn&, CancelScope&>::ValueType;

        struct Runner {
            CancelSlot* slot;
            Fn body;

            static Task<Result> exec(CancelSlot* slot, CancelScope& scope, Fn body) {
                const Bind binding{*slot, scope};
                if constexpr (std::is_void_v<Result>) {
                    co_await body(scope);
                } else {
                    co_return co_await body(scope);
                }
            }

            Task<Result> operator()(CancelScope& scope) { return exec(slot, scope, std::move(body)); }
        };

        co_return co_await with_cancel_scope(Runner{this, std::move(fn)});
    }

    /// Run a task inside a child scope bound to this slot.
    /// Checks for latched cancellation before awaiting `task`.
    template<typename T>
    [[nodiscard]] Task<ScopeOutcome<T>> run(Task<T> task) {
        struct Runner {
            CancelSlot* slot;
            Task<T> body;

            static Task<T> exec(CancelSlot* slot, CancelScope& scope, Task<T> body) {
                const Bind binding{*slot, scope};
                scope.throw_if_cancelled();
                if constexpr (std::is_void_v<T>) {
                    co_await std::move(body);
                } else {
                    co_return co_await std::move(body);
                }
            }

            Task<T> operator()(CancelScope& scope) { return exec(slot, scope, std::move(body)); }
        };

        co_return co_await with_cancel_scope(Runner{this, std::move(task)});
    }

private:
    std::atomic<bool> cancelled_{false};
    CancelScope* scope_{nullptr};
};

}  // namespace coro

#endif  // YADDNSC_CORO_CANCEL_SLOT_HPP
