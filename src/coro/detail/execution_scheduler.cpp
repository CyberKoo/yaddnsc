//
// Coroutine runtime — execution scheduler and reap transaction implementation.
//

#include "execution_scheduler.h"

#include <cassert>
#include <coroutine>
#include <exception>

#include "coro/detail/result_state.hpp"

namespace coro::detail {

void ExecutionScheduler::schedule(ExecutionRecord& record) noexcept {
    assert(!record.ready_hook_.linked() && "record scheduled twice while already ready");
    if (record.ready_hook_.linked()) {
        std::terminate();
    }
    ready_.push_back(record.ready_hook_);
}

void ExecutionScheduler::mark_terminal(ExecutionRecord& record) noexcept {
    record.mark_terminal();
    if (record.unretired_children() == 0) {
        reap_candidates_.push_back(record.reap_hook_);
    }
}

void ExecutionScheduler::register_execution(ExecutionRecord& record) noexcept {
    registry_.push_back(record.registry_hook_);
}

void ExecutionScheduler::reap() noexcept {
    assert(!reaping_ && "recursive advance from inside the reap transaction");
    if (reaping_) {
        std::terminate();
    }
    reaping_ = true;
    while (ExecutionRecord* record = reap_candidates_.pop_front()) {
        record->begin_reap();
        std::coroutine_handle<> frame = record->take_frame();
        frame.destroy();
        record->registry_hook_.unlink();
        ExecutionRecord* const parent = record->parent();
        record->detach_from_parent();
        record->mark_retired();
        record->result()->publish_ready();
        if (parent != nullptr) {
            if (parent->phase() == ExecutionPhase::TERMINAL && parent->unretired_children() == 0) {
                reap_candidates_.push_back(parent->reap_hook_);
            }
        } else {
            assert(registry_.empty() && "root retired while the execution registry is not empty");
            if (!registry_.empty()) {
                std::terminate();
            }
        }
        record->notify_retired();
    }
    reaping_ = false;
}

std::size_t ExecutionScheduler::drain_ready() {
    ForwardList<std::coroutine_handle<>> batch;
    batch.splice_all(ready_);
    std::size_t resumed = 0;
    while (std::coroutine_handle<> frame = batch.pop_front()) {
        frame.resume();
        ++resumed;
    }
    if (!reap_candidates_.empty()) {
        reap();
    }
    return resumed;
}

}  // namespace coro::detail
