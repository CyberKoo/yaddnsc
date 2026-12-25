// Coroutine runtime — the state an AsyncMutex and its guard share.
#ifndef YADDNSC_CORO_DETAIL_MUTEX_STATE_HPP
#define YADDNSC_CORO_DETAIL_MUTEX_STATE_HPP

#include "coro/detail/intrusive_list.hpp"
#include "coro/detail/wait_operation.hpp"

namespace coro::detail {

/// One queued lock request.
struct MutexWaiter {
    MutexWaiter() noexcept { hook.bind(*this); }

    MutexWaiter(const MutexWaiter&) = delete;
    MutexWaiter& operator=(const MutexWaiter&) = delete;
    MutexWaiter(MutexWaiter&&) = delete;
    MutexWaiter& operator=(MutexWaiter&&) = delete;

    IntrusiveHook<MutexWaiter> hook{};
    WaitOperation* operation = nullptr;
    bool granted = false;
};

/// Encapsulated lock flag and FIFO waiter queue of one AsyncMutex.
class MutexState {
public:
    MutexState() noexcept = default;
    MutexState(const MutexState&) = delete;
    MutexState& operator=(const MutexState&) = delete;
    MutexState(MutexState&&) = delete;
    MutexState& operator=(MutexState&&) = delete;

    [[nodiscard]] bool locked() const noexcept { return locked_; }

    /// Take the lock if free. Returns false when a waiter is already queued.
    [[nodiscard]] bool try_acquire() noexcept {
        if (locked_) {
            return false;
        }
        locked_ = true;
        return true;
    }

    void enqueue(MutexWaiter& waiter) noexcept { queue_.push_back(waiter.hook); }

    /// Hand the lock to the next live waiter (FIFO); release it if none.
    void release() noexcept {
        while (MutexWaiter* waiter = queue_.pop_front()) {
            if (waiter->operation->resume_pending()) {
                continue;  // cancelled before the hand-off
            }
            waiter->granted = true;
            waiter->operation->event_ready();
            return;  // lock stays held, transferred to that waiter
        }
        locked_ = false;
    }

    /// Remove a waiter whose scope was cancelled before it was granted.
    static void drop(MutexWaiter& waiter) noexcept { waiter.hook.unlink(); }

private:
    bool locked_ = false;
    IntrusiveList<MutexWaiter> queue_;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_MUTEX_STATE_HPP
