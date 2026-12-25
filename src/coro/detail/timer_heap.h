//
// Coroutine runtime — indexed binary min-heap timer queue.
//

#ifndef YADDNSC_CORO_DETAIL_TIMER_HEAP_H
#define YADDNSC_CORO_DETAIL_TIMER_HEAP_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "coro/time.h"

namespace coro::detail {

class TimerNode;

/// Pure indexed binary min-heap ordered by (deadline, sequence).
/// Loop-thread only; holds no scheduling or diagnostic dependencies.
class TimerHeap {
public:
    TimerHeap() = default;
    ~TimerHeap() noexcept;

    TimerHeap(const TimerHeap&) = delete;
    TimerHeap& operator=(const TimerHeap&) = delete;

    void add(TimerNode& timer, TimePoint deadline, void (*action)(void*) noexcept, void* context);
    /// Disarm `timer`. Returns true if it was armed and removed, false otherwise.
    [[nodiscard]] bool remove(TimerNode& timer) noexcept;
    /// Pop and return the earliest timer whose deadline <= `now`, or nullptr.
    [[nodiscard]] TimerNode* pop_due(TimePoint now) noexcept;

    [[nodiscard]] bool empty() const noexcept { return timers_.empty(); }

    [[nodiscard]] TimerNode* min() const noexcept { return timers_.empty() ? nullptr : timers_.front(); }

private:
    void push(TimerNode& timer);
    void erase(TimerNode& timer) noexcept;
    void sift_up(std::size_t index) noexcept;
    void sift_down(std::size_t index) noexcept;
    [[nodiscard]] TimerNode* pop() noexcept;

    std::vector<TimerNode*> timers_;
    std::uint64_t sequence_ = 0;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_TIMER_HEAP_H
