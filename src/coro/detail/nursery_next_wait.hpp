// Coroutine runtime — the frame-free consumer of Nursery::next<T>().
#ifndef YADDNSC_CORO_DETAIL_NURSERY_NEXT_WAIT_HPP
#define YADDNSC_CORO_DETAIL_NURSERY_NEXT_WAIT_HPP

#include <cassert>
#include <coroutine>
#include <exception>
#include <optional>
#include <type_traits>

#include "coro/cancel_scope.h"
#include "coro/detail/execution_record.hpp"
#include "coro/detail/nursery_state.hpp"
#include "coro/detail/promise_base.h"
#include "coro/detail/result_state.hpp"
#include "coro/detail/wait_operation.hpp"
#include "coro/fwd.h"

namespace coro::detail {

/// Parks the caller's own execution record instead of starting a nested Task,
/// claiming a matching result when the nursery publishes one.
/// Composes NextWaiter privately so callers cannot tamper with intrusive hooks
/// or callback pointers.
template<typename T>
class NextAwaitable final {
public:
    explicit NextAwaitable(NurseryState& nursery) noexcept : state_(&nursery) {
        waiter_.type_tag = &TypeTag<T>::VALUE;
        waiter_.owner = this;
        waiter_.try_satisfy = &NextAwaitable::satisfy_thunk;
    }

    NextAwaitable(const NextAwaitable&) = delete;
    NextAwaitable& operator=(const NextAwaitable&) = delete;
    NextAwaitable(NextAwaitable&&) = delete;
    NextAwaitable& operator=(NextAwaitable&&) = delete;

    ~NextAwaitable() noexcept {
        assert(!waiter_.hook.linked() && !wait_.subscribed() && "destroying an active next<T>() wait");
        if (waiter_.hook.linked() || wait_.subscribed()) {
            std::terminate();
        }
    }

    constexpr bool await_ready() const noexcept { return false; }

    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        ExecutionRecord& record = require_execution(handle.promise());
        state_->validate_consumer(record);
        scope_ = record.scope();
        if (scope_ != nullptr) {
            scope_->throw_if_cancelled();
        }
        if (try_claim_or_exhaust()) {
            return false;
        }
        wait_.begin(record);
        state_->add_next_waiter(waiter_);
        if (scope_ != nullptr) {
            wait_.subscribe_cancel(*scope_, this, &NextAwaitable::on_cancel);
        }
        wait_.commit_suspend();
        return true;
    }

    std::optional<Result<T>> await_resume() {
        if (wait_.started()) {
            wait_.begin_resume();
            wait_.finish();
        }
        NurseryState::remove_next_waiter(waiter_);
        if (scope_ != nullptr && scope_->cancelled()) {
            release_claim();
            scope_->throw_if_cancelled();
        }
        if (exhausted_) {
            return std::nullopt;
        }
        assert(claimed_ != nullptr && "next<T>() resumed without a result");
        if (claimed_ == nullptr) {
            std::terminate();
        }
        ChildEntry<T>& entry = *claimed_;
        claimed_ = nullptr;
        ResultState<T>& outcome = entry.outcome();
        outcome.commit_consumed();
        const ConsumedEntry consume{entry};
        assert(outcome.content() != ResultContent::CANCELLED && "cancelled child reached next<T>()");
        if (outcome.content() == ResultContent::CANCELLED) {
            std::terminate();
        }
        if (outcome.content() == ResultContent::ERROR) {
            return std::optional<Result<T>>{std::in_place, std::unexpect, outcome.error()};
        }
        if constexpr (std::is_void_v<T>) {
            return std::optional<Result<T>>{std::in_place};
        } else {
            return std::optional<Result<T>>{std::in_place, std::in_place, outcome.take_value()};
        }
    }

private:
    static bool satisfy_thunk(void* owner) noexcept { return static_cast<NextAwaitable*>(owner)->satisfy(); }

    bool try_claim_or_exhaust() noexcept {
        if (ChildEntryBase* claimed = state_->claim_completed(waiter_.type_tag)) {
            claimed_ = static_cast<ChildEntry<T>*>(claimed);
            return true;
        }
        if (!state_->has_pending(waiter_.type_tag)) {
            exhausted_ = true;
            return true;
        }
        return false;
    }

    bool satisfy() noexcept {
        if (!try_claim_or_exhaust()) {
            return false;
        }
        NurseryState::remove_next_waiter(waiter_);
        wait_.event_ready();
        return true;
    }

    void release_claim() noexcept {
        if (claimed_ != nullptr) {
            state_->release_claim(*claimed_);
            claimed_ = nullptr;
        }
    }

    static CancelAction on_cancel(void* context) noexcept {
        auto& self = *static_cast<NextAwaitable*>(context);
        NurseryState::remove_next_waiter(self.waiter_);
        self.release_claim();
        return CancelAction::RESUME;
    }

    NextWaiter waiter_{};
    NurseryState* state_;
    ChildEntry<T>* claimed_ = nullptr;
    bool exhausted_ = false;
    CancelScope* scope_ = nullptr;
    WaitOperation wait_{};
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_NURSERY_NEXT_WAIT_HPP
