// Coroutine runtime — internal timer-heap node.
#ifndef YADDNSC_CORO_DETAIL_TIMER_NODE_H
#define YADDNSC_CORO_DETAIL_TIMER_NODE_H

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>

#include "coro/time.h"

namespace coro::detail {

class TimerHeap;

/// Entry in the loop's timer heap. The waiting frame owns the node and must
/// remove it before destruction. Heap bookkeeping fields are private to
/// TimerHeap; destroying an armed node terminates in Release (assert in Debug).
class TimerNode {
public:
    TimerNode() noexcept = default;

    ~TimerNode() noexcept {
        assert(!in_heap_ && "timer node destroyed while still armed in timer heap");
        if (in_heap_) {
            std::terminate();
        }
    }

    TimerNode(const TimerNode&) = delete;
    TimerNode& operator=(const TimerNode&) = delete;
    TimerNode(TimerNode&&) = delete;
    TimerNode& operator=(TimerNode&&) = delete;

    [[nodiscard]] bool armed() const noexcept { return in_heap_; }

    TimePoint deadline{};
    void (*action)(void*) noexcept = nullptr;
    void* context = nullptr;

private:
    friend class TimerHeap;

    std::uint64_t sequence_ = 0;
    std::size_t heap_index_ = 0;
    bool in_heap_ = false;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_TIMER_NODE_H
