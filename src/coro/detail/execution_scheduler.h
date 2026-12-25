//
// Coroutine runtime — execution registry, ready queue, and reap transaction.
//

#ifndef YADDNSC_CORO_DETAIL_EXECUTION_SCHEDULER_H
#define YADDNSC_CORO_DETAIL_EXECUTION_SCHEDULER_H

#include <coroutine>
#include <cstddef>

#include "coro/detail/execution_record.hpp"
#include "coro/detail/forward_list.hpp"
#include "coro/detail/intrusive_list.hpp"

namespace coro {
class Loop;
}  // namespace coro

namespace coro::detail {

/// Out-of-line Loop execution hooks so task/nursery headers never include loop.h.
void schedule_execution(Loop& loop, ExecutionRecord& record) noexcept;
void mark_execution_terminal(Loop& loop, ExecutionRecord& record) noexcept;
void register_execution(Loop& loop, ExecutionRecord& record) noexcept;

/// Owns the loop's live execution registry, ready queue, and retirement queue.
/// Loop-thread only.
class ExecutionScheduler {
public:
    ExecutionScheduler() = default;
    ExecutionScheduler(const ExecutionScheduler&) = delete;
    ExecutionScheduler& operator=(const ExecutionScheduler&) = delete;

    void schedule(ExecutionRecord& record) noexcept;
    void mark_terminal(ExecutionRecord& record) noexcept;
    void register_execution(ExecutionRecord& record) noexcept;

    void reap() noexcept;
    [[nodiscard]] std::size_t drain_ready();

    [[nodiscard]] bool has_ready() const noexcept { return !ready_.empty(); }

    [[nodiscard]] bool has_reap_candidates() const noexcept { return !reap_candidates_.empty(); }

    [[nodiscard]] bool empty() const noexcept {
        return registry_.empty() && ready_.empty() && reap_candidates_.empty();
    }

    [[nodiscard]] bool reaping() const noexcept { return reaping_; }

private:
    IntrusiveList<ExecutionRecord> registry_;
    ForwardList<std::coroutine_handle<>> ready_;
    ForwardList<ExecutionRecord*> reap_candidates_;
    bool reaping_ = false;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_EXECUTION_SCHEDULER_H
