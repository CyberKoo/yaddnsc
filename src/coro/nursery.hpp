// Coroutine runtime — nursery capabilities and single-consumer child results.
#ifndef YADDNSC_CORO_NURSERY_HPP
#define YADDNSC_CORO_NURSERY_HPP

#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#include "coro/cancel_scope.h"
#include "coro/detail/nursery_join.hpp"
#include "coro/detail/nursery_next_wait.hpp"  // IWYU pragma: export
#include "coro/detail/nursery_state.hpp"
#include "coro/detail/task_promise.hpp"  // IWYU pragma: export
#include "coro/fwd.h"
#include "coro/task.hpp"

namespace coro {

/// A single-consumer result capability, shared across copies and next<T>().
///
/// Ownership: copies of a Handle refer to the same child result; there is no
/// independent state per copy. Exactly one consumer — one awaiting copy or one
/// Nursery::next<T>() pickup — claims the result. A consumed result is also
/// excluded from the GroupError a supervised nursery collects.
/// Thread safety: loop thread only, like the nursery that produced it.
template<typename T>
class Handle {
public:
    /// An empty handle awaits nothing and always throws when awaited.
    Handle() = default;

    /// True when the child's result is available and not yet consumed.
    ///
    /// This is a snapshot, not a reservation: valid() does not claim the
    /// result, and awaiting can still fail when another consumer (a Handle
    /// copy or next<T>()) claimed it in between.
    [[nodiscard]] bool valid() const noexcept {
        return entry_ != nullptr && entry_->owner != nullptr && entry_->available();
    }

    /// Claim and await the child's result.
    ///
    /// Yields the child's value; a defect that aborted the child is rethrown
    /// at this await point. Throws std::logic_error when the handle is empty
    /// or the result is already reserved or consumed by another consumer.
    /// Cancelling the awaiting scope throws coro::Cancelled and releases the
    /// claim without consuming the result or cancelling the producer.
    [[nodiscard]] detail::JoinAwaiter<T> operator co_await() const& noexcept { return detail::JoinAwaiter<T>{entry_}; }

    [[nodiscard]] detail::JoinAwaiter<T> operator co_await() && noexcept {
        return detail::JoinAwaiter<T>{std::move(entry_)};
    }

private:
    friend class Nursery;

    explicit Handle(std::shared_ptr<detail::ChildEntry<T>> entry) noexcept : entry_(std::move(entry)) {}

    std::shared_ptr<detail::ChildEntry<T>> entry_;
};

namespace detail {

template<typename Resources, typename Fn>
Task<void> run_nursery(std::optional<Resources> resources, std::optional<Fn> fn, NurseryPolicy policy);

}  // namespace detail

/// Borrowed concurrency capability supplied only by with_nursery().
class Nursery {
public:
    Nursery(const Nursery&) = delete;
    Nursery& operator=(const Nursery&) = delete;
    Nursery(Nursery&&) = delete;
    Nursery& operator=(Nursery&&) = delete;

    /// Start `task` as a child of this nursery and return its result handle.
    ///
    /// The child is scheduled onto the loop's ready queue; it never starts
    /// inline here. Throws std::logic_error when `task` is not valid or the
    /// nursery no longer admits children — admission closes when the
    /// with_nursery body exits or the nursery is torn down, and under
    /// FAIL_FAST already when the first child defect surfaces. Loop thread
    /// only, like the rest of the nursery.
    template<typename T>
    Handle<T> spawn(Task<T> task) {
        check_admission(task.valid());
        auto entry = state_->prepare_child<T>(&detail::TypeTag<T>::VALUE);
        start_nursery_child(task, *entry);
        return Handle<T>{std::move(entry)};
    }

    /// Start `task` as a child whose result is never published.
    ///
    /// The child is invisible to next<T>() and hands out no Handle. Its
    /// defects still follow the nursery policy: under FAIL_FAST the first
    /// defect cancels the nursery and propagates; under SUPERVISOR a failure
    /// is unobserved by construction and joins the GroupError. Same admission
    /// contract as spawn().
    void spawn_discard(Task<void> task) {
        check_admission(task.valid());
        auto& entry = state_->prepare_discard_child();
        start_nursery_child(task, entry);
    }

    /// Await the next unconsumed child result of type `T`.
    ///
    /// Yields std::optional<Result<T>>: the child's value or, when the child
    /// failed, its captured exception — a child failure arrives inside the
    /// Result and is never thrown here. nullopt means no result of type `T`
    /// is available or in flight at that moment; it is not a permanent
    /// end-of-stream, because later spawn() calls can produce more.
    /// A consumed result is picked up at most once across next<T>() and every
    /// Handle. Throws coro::Cancelled when the awaiting scope is cancelled,
    /// and std::logic_error when awaited outside the nursery's own frame
    /// tree.
    template<typename T>
    [[nodiscard]] detail::NextAwaitable<T> next() {
        return detail::NextAwaitable<T>{*state_};
    }

    /// Request cancellation of the nursery body and children; does not drain.
    void cancel() noexcept { state_->scope().cancel(); }

    /// Borrow the nursery scope until with_nursery finishes.
    [[nodiscard]] CancelScope& scope() noexcept { return state_->scope(); }

private:
    template<typename Resources, typename Fn>
    friend Task<void> detail::run_nursery(std::optional<Resources>, std::optional<Fn>, NurseryPolicy);
    friend struct detail::NurseryAccess;

    explicit Nursery(detail::NurseryState* state) noexcept : state_(state) { state_->bind_nursery(*this); }

    void check_admission(bool valid_task) const {
        if (!state_->accepting() || !valid_task) {
            throw std::logic_error("spawn requires an open nursery and a valid task");
        }
    }

    /// No-throw activation commit delegated to TaskAccess (single activation gate).
    template<typename T>
    void start_nursery_child(Task<T>& task, detail::ChildEntry<T>& entry) noexcept {
        detail::TaskAccess::start_child<&detail::nursery_child_terminal, &detail::nursery_child_retired>(
            task, entry.record, entry.typed_result, *state_->loop(), state_->scope(), *state_->runner(), &entry);
    }

    detail::NurseryState* state_;
};

inline std::shared_ptr<detail::NurseryLifetime> detail::NurseryAccess::lifetime(Nursery& nursery) noexcept {
    return nursery.state_->lifetime();
}

}  // namespace coro

#endif  // YADDNSC_CORO_NURSERY_HPP
