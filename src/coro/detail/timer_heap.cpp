//
// Coroutine runtime — indexed binary min-heap timer queue implementation.
//

#include "timer_heap.h"

#include <cassert>
#include <exception>
#include <utility>

#include "coro/detail/timer_node.h"

namespace coro::detail {

TimerHeap::~TimerHeap() noexcept {
    assert(timers_.empty() && "timer heap destroyed with armed timers");
    if (!timers_.empty()) {
        std::terminate();
    }
}

void TimerHeap::add(TimerNode& timer, TimePoint deadline, void (*action)(void*) noexcept, void* context) {
    assert(!timer.in_heap_ && "timer already armed");
    if (timer.in_heap_) {
        std::terminate();
    }
    timer.deadline = deadline;
    timer.sequence_ = sequence_++;
    timer.action = action;
    timer.context = context;
    push(timer);
}

bool TimerHeap::remove(TimerNode& timer) noexcept {
    if (!timer.in_heap_) {
        return false;
    }
    erase(timer);
    return true;
}

TimerNode* TimerHeap::pop_due(const TimePoint now) noexcept {
    TimerNode* next = min();
    if (next == nullptr || next->deadline > now) {
        return nullptr;
    }
    return pop();
}

void TimerHeap::push(TimerNode& timer) {
    timer.heap_index_ = timers_.size();
    timers_.push_back(&timer);
    timer.in_heap_ = true;
    sift_up(timer.heap_index_);
}

void TimerHeap::erase(TimerNode& timer) noexcept {
    const std::size_t index = timer.heap_index_;
    timer.in_heap_ = false;
    const std::size_t last = timers_.size() - 1;
    if (index != last) {
        timers_[index] = timers_[last];
        timers_[index]->heap_index_ = index;
    }
    timers_.pop_back();
    if (index < timers_.size()) {
        sift_down(index);
        sift_up(index);
    }
}

TimerNode* TimerHeap::pop() noexcept {
    TimerNode* top = timers_.front();
    erase(*top);
    return top;
}

void TimerHeap::sift_up(std::size_t index) noexcept {
    while (index > 0) {
        const std::size_t parent = (index - 1) / 2;
        const TimerNode& a = *timers_[index];
        const TimerNode& b = *timers_[parent];
        if (a.deadline > b.deadline || (a.deadline == b.deadline && a.sequence_ >= b.sequence_)) {
            break;
        }
        std::swap(timers_[index], timers_[parent]);
        timers_[index]->heap_index_ = index;
        timers_[parent]->heap_index_ = parent;
        index = parent;
    }
}

void TimerHeap::sift_down(std::size_t index) noexcept {
    const std::size_t count = timers_.size();
    for (;;) {
        const std::size_t left = 2 * index + 1;
        const std::size_t right = left + 1;
        std::size_t smallest = index;
        auto less = [this](std::size_t lhs, std::size_t rhs) {
            const TimerNode& a = *timers_[lhs];
            const TimerNode& b = *timers_[rhs];
            return a.deadline < b.deadline || (a.deadline == b.deadline && a.sequence_ < b.sequence_);
        };
        if (left < count && less(left, smallest)) {
            smallest = left;
        }
        if (right < count && less(right, smallest)) {
            smallest = right;
        }
        if (smallest == index) {
            return;
        }
        std::swap(timers_[index], timers_[smallest]);
        timers_[index]->heap_index_ = index;
        timers_[smallest]->heap_index_ = smallest;
        index = smallest;
    }
}

}  // namespace coro::detail
