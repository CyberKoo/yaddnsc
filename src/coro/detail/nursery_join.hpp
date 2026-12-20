// Coroutine runtime — the single-consumer result reservation behind Handle.
//
// Lives beside the other awaiters: the awaiter a public header awaits with is a
// detail type, and nursery.hpp includes it rather than inlining it. It needs
// NurseryState complete — the join path validates its consumer and wakes the
// next<T>() list — so it sits above nursery_state.hpp, never below it.
#ifndef YADDNSC_CORO_DETAIL_NURSERY_JOIN_HPP
#define YADDNSC_CORO_DETAIL_NURSERY_JOIN_HPP

#include <cassert>
#include <coroutine>
#include <exception>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "coro/cancel_scope.h"
#include "coro/detail/nursery_state.hpp"
#include "coro/detail/promise_base.h"
#include "coro/detail/wait_operation.h"

namespace coro::detail {

/// A single-consumer result reservation, cancellable independently of its producer.
template<typename T>
class JoinAwaiter {
public:
    explicit JoinAwaiter(std::shared_ptr<ChildEntry<T>> claimed) noexcept : entry_(std::move(claimed)) {}

    JoinAwaiter(const JoinAwaiter&) = delete;
    JoinAwaiter& operator=(const JoinAwaiter&) = delete;
    JoinAwaiter(JoinAwaiter&&) = delete;
    JoinAwaiter& operator=(JoinAwaiter&&) = delete;

    // Started frames are reaped by the loop, never destroyed while parked. Do
    // not release the reservation here: a waiter that is still armed or still
    // holding the result would refer to this object.
    ~JoinAwaiter() noexcept {
        assert(!reserved_ && !wait_.subscribed() && "destroying an active Handle result wait");
        if (reserved_ || wait_.subscribed()) {
            std::terminate();
        }
    }

    constexpr bool await_ready() const noexcept { return false; }

    /// Reserves the result for this wait and parks unless the reap transaction
    /// already published it. Cancelling the wait releases the reservation; it
    /// never consumes the result and never cancels the producer.
    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        ExecutionRecord& record = require_execution(handle.promise());
        scope_ = record.scope();
        if (scope_ != nullptr) {
            scope_->throw_if_cancelled();
        }
        if (entry_ == nullptr || entry_->owner == nullptr || !entry_->available()) {
            throw std::logic_error("Handle requires an unclaimed child result");
        }
        entry_->owner->validate_consumer(record);
        if (!entry_->owner->reserve_entry(*entry_)) {
            throw std::logic_error("Handle result is already reserved");
        }
        reserved_ = true;
        // A reservation change may release a next<T>() waiter that is looking for
        // this very child.
        entry_->owner->wake_next(entry_->channel);
        if (entry_->result()->ready()) {
            return false;
        }
        wait_.begin(record);
        entry_->join_waiter = &wait_;
        if (scope_ != nullptr) {
            wait_.subscribe_cancel(*scope_, this, &JoinAwaiter<T>::on_cancel);
        }
        wait_.commit_suspend();
        return true;
    }

    /// Hand the reservation back so another consumer may still claim the result.
    void release() noexcept {
        if (!reserved_) {
            return;
        }
        if (entry_->join_waiter == &wait_) {
            entry_->join_waiter = nullptr;
        }
        if (entry_->owner != nullptr) {
            entry_->owner->release_entry_reservation(*entry_);
        } else {
            entry_->result()->release_reservation();
        }
        reserved_ = false;
        if (entry_->owner != nullptr) {
            entry_->owner->wake_next(entry_->channel);
        }
    }

    T await_resume() {
        if (wait_.started()) {
            wait_.begin_resume();
            wait_.finish();
        }
        if (scope_ != nullptr && scope_->cancelled()) {
            release();
            scope_->throw_if_cancelled();
        }
        ResultState<T>& outcome = entry_->outcome();
        // Consumption is committed before the payload moves: a throwing move
        // still ends the consumption, so a half-moved value is never retried.
        outcome.commit_consumed();
        entry_->join_waiter = nullptr;
        reserved_ = false;
        const ConsumedEntry consume{*entry_};
        if (outcome.content() != ResultContent::VALUE) {
            std::rethrow_exception(outcome.error());
        }
        if constexpr (std::is_void_v<T>) {
            return;
        } else {
            return outcome.take_value();
        }
    }

private:
    /// A cancelled wait gives the reservation back and resumes; the producer is
    /// untouched, and the result stays consumable.
    static CancelAction on_cancel(void* context) noexcept {
        static_cast<JoinAwaiter<T>*>(context)->release();
        return CancelAction::RESUME;
    }

    std::shared_ptr<ChildEntry<T>> entry_;
    CancelScope* scope_ = nullptr;
    CancelSubscription subscription_{};
    WaitOperation wait_{subscription_};
    bool reserved_ = false;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_NURSERY_JOIN_HPP
