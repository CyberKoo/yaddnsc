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
template<typename T>
class Handle {
public:
    Handle() = default;

    [[nodiscard]] bool valid() const noexcept {
        return entry_ != nullptr && entry_->owner != nullptr && entry_->available();
    }

    detail::JoinAwaiter<T> operator co_await() noexcept { return detail::JoinAwaiter<T>{entry_}; }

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

    template<typename T>
    Handle<T> spawn(Task<T> task) {
        check_admission(task.valid());
        auto entry = state_->prepare_child<T>(&detail::TypeTag<T>::VALUE);
        start_nursery_child(task, *entry);
        return Handle<T>{std::move(entry)};
    }

    void spawn_discard(Task<void> task) {
        check_admission(task.valid());
        auto entry = state_->prepare_child<void>(nullptr);
        start_nursery_child(task, *entry);
    }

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
