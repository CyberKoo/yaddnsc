//
// Coroutine runtime — lock-free MPSC cross-thread inbox implementation.
//

#include "inbox.h"

#include <exception>
#include <memory>
#include <utility>

#include "coro/detail/inbox_node.h"

namespace coro::detail {

namespace {

/// The heap closure behind the generic post(): one node per post, destroyed
/// after it runs or at loop teardown. Offload completions ride nodes embedded
/// in their own state instead and never touch this path.
struct ClosureNode {
    InboxNode node;
    std::function<void()> fn;
};

void run_closure_node(InboxNode& node) noexcept {
    const std::unique_ptr<ClosureNode> owner{static_cast<ClosureNode*>(node.context)};
    try {
        owner->fn();
    } catch (...) {
        // post() contract: the callback must not throw. An escaping exception
        // is a fatal dispatch failure — the remaining queue cannot be unwound.
        std::terminate();
    }
}

void dispose_closure_node(InboxNode& node) noexcept {
    const std::unique_ptr<ClosureNode> discard{static_cast<ClosureNode*>(node.context)};
}

}  // namespace

void CrossThreadInbox::push_closure(std::function<void()> fn) {
    auto node = std::make_unique<ClosureNode>();
    node->node.run = &run_closure_node;
    node->node.dispose = &dispose_closure_node;
    node->fn = std::move(fn);
    ClosureNode* const posted = node.release();
    posted->node.context = posted;
    push_node(posted->node);
}

void CrossThreadInbox::push_node(InboxNode& node) noexcept {
    // Treiber push: link before the publishing CAS. Nodes are never re-posted
    // before running, so the stack needs no ABA guard (see detail/inbox_node.h).
    node.next = head_.load(std::memory_order_relaxed);
    while (!head_.compare_exchange_weak(node.next, &node, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

InboxBatch CrossThreadInbox::take_fifo() noexcept {
    InboxNode* stack = head_.exchange(nullptr, std::memory_order_acquire);
    InboxNode* fifo = nullptr;
    std::size_t count = 0;
    while (stack != nullptr) {
        InboxNode* next = stack->next;
        stack->next = fifo;
        fifo = stack;
        stack = next;
        ++count;
    }
    return InboxBatch{fifo, count};
}

void CrossThreadInbox::dispatch_fifo(InboxNode* fifo) noexcept {
    while (fifo != nullptr) {
        InboxNode* node = fifo;
        fifo = fifo->next;
        node->run(*node);
    }
}

void CrossThreadInbox::dispose_orphans() noexcept {
    InboxNode* orphans = head_.exchange(nullptr, std::memory_order_acquire);
    while (orphans != nullptr) {
        InboxNode* next = orphans->next;
        if (orphans->dispose != nullptr) {
            orphans->dispose(*orphans);
        }
        orphans = next;
    }
}

}  // namespace coro::detail
