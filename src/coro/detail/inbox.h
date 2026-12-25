//
// Coroutine runtime — lock-free MPSC cross-thread inbox.
//

#ifndef YADDNSC_CORO_DETAIL_INBOX_H
#define YADDNSC_CORO_DETAIL_INBOX_H

#include <atomic>
#include <cstddef>
#include <functional>

namespace coro::detail {

struct InboxNode;

struct InboxBatch {
    InboxNode* head = nullptr;
    std::size_t count = 0;
};

/// Pure lock-free producer stack drained in FIFO order on the loop thread.
class CrossThreadInbox {
public:
    CrossThreadInbox() = default;

    CrossThreadInbox(const CrossThreadInbox&) = delete;
    CrossThreadInbox& operator=(const CrossThreadInbox&) = delete;

    void push_closure(std::function<void()> fn);
    void push_node(InboxNode& node) noexcept;

    [[nodiscard]] bool empty_relaxed() const noexcept { return head_.load(std::memory_order_relaxed) == nullptr; }

    [[nodiscard]] bool empty_acquire() const noexcept { return head_.load(std::memory_order_acquire) == nullptr; }

    /// Steal the producer stack and reverse it into FIFO order.
    [[nodiscard]] InboxBatch take_fifo() noexcept;

    /// Dispatch a FIFO batch taken from take_fifo().
    static void dispatch_fifo(InboxNode* fifo) noexcept;

    /// Dispose orphaned nodes during teardown without running callbacks.
    void dispose_orphans() noexcept;

private:
    std::atomic<InboxNode*> head_{nullptr};
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_INBOX_H
