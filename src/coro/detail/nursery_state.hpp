// Coroutine runtime — scope-owned child entries and the nursery's bookkeeping.
//
// The Handle reservation awaitable lives in detail/nursery_join.hpp, and the
// next<T>() consumer awaitable lives in detail/nursery_next_wait.hpp.
#ifndef YADDNSC_CORO_DETAIL_NURSERY_STATE_HPP
#define YADDNSC_CORO_DETAIL_NURSERY_STATE_HPP

#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include "coro/cancel_scope.h"
#include "coro/detail/access.h"
#include "coro/detail/execution_record.h"
#include "coro/detail/intrusive_list.hpp"
#include "coro/detail/promise_base.h"
#include "coro/detail/result_state.hpp"
#include "coro/detail/wait_operation.h"
#include "coro/fwd.h"

namespace coro::detail {

template<typename T>
struct TypeTag {
    static constexpr int VALUE = 0;
};

struct NurseryState;
struct ChildEntryBase;
struct NextWaiter;
struct TypeChannel;

/// One nursery child: its execution record and its result slot share a single
/// allocation, so the frame's owner and its outcome live and die together.
///
/// The record is the only thing that owns a started frame; the entry only
/// borrows a reference to it. Consumption state lives in the result, not in the
/// entry, so a Handle and the nursery's completion queue always agree on who owns
/// the outcome.
struct ChildEntryBase {
    ChildEntryBase() noexcept { completed_hook.bind(*this); }

    ChildEntryBase(const ChildEntryBase&) = delete;
    ChildEntryBase& operator=(const ChildEntryBase&) = delete;

    /// Execution record of this child; its registry and queue memberships are
    /// cleared by the loop's reap transaction before this entry may go away.
    ExecutionRecord record;

    /// The nursery, or null once the entry was consumed or the nursery exited.
    NurseryState* owner = nullptr;
    void (*clear_payload)(ChildEntryBase&) noexcept = nullptr;
    std::size_t index = 0;
    /// Per-type channel in NurseryState::channels; null for a discarded child.
    TypeChannel* channel = nullptr;
    /// The wait parked on this child's result, if any. Owned by the awaiting
    /// frame; the entry only borrows it between reservation and resume.
    WaitOperation* join_waiter = nullptr;
    /// Completion-queue membership, in retirement order.
    IntrusiveHook<ChildEntryBase> completed_hook;

    [[nodiscard]] bool is_discard() const noexcept { return channel == nullptr; }

    [[nodiscard]] ResultStateBase* result() const noexcept { return record.result(); }

    /// True while nobody owns the outcome: not reserved, consumed or expired.
    [[nodiscard]] bool available() const noexcept { return result()->consumption() == ResultConsumption::AVAILABLE; }

    /// True for a recorded defect. Cancellation is control flow, not a defect.
    [[nodiscard]] bool failed() const noexcept { return result()->content() == ResultContent::ERROR; }
};

/// A typed child entry: the untyped bookkeeping plus the result slot for `T`.
template<typename T>
struct ChildEntry final : ChildEntryBase {
    ChildEntry() noexcept {
        clear_payload = [](ChildEntryBase& entry) noexcept {
            static_cast<ChildEntry&>(entry).typed_result.clear_payload();
        };
    }

    ~ChildEntry() noexcept { record.validate_host_lifetime(); }

    ResultState<T> typed_result;

    /// The typed slot this entry was activated with; the record holds the same
    /// object through its base pointer.
    [[nodiscard]] ResultState<T>& outcome() noexcept { return typed_result; }
};

/// One parked next<T>() waiter. The typed awaitable derives from this base so
/// the nursery can satisfy a mixed-type waiter list without templates.
struct NextWaiter {
    NextWaiter() noexcept { hook.bind(*this); }

    NextWaiter(const NextWaiter&) = delete;
    NextWaiter& operator=(const NextWaiter&) = delete;
    NextWaiter(NextWaiter&&) = delete;
    NextWaiter& operator=(NextWaiter&&) = delete;

    IntrusiveHook<NextWaiter> hook;
    const void* type_tag = nullptr;
    /// Claims a matching result or reports exhaustion. False means no claimable
    /// matching result remains but one may still become claimable — a live producer
    /// will publish, or a reserved result can be handed back — so without another
    /// event, later waiters of the same type cannot be satisfied either.
    bool (*try_satisfy)(NextWaiter&) noexcept = nullptr;
};

/// Per-type completion queue, waiter list, and O(1) availability counters.
/// Stored in a node-based map so channel addresses remain stable across spawns.
struct TypeChannel {
    TypeChannel() noexcept = default;
    TypeChannel(const TypeChannel&) = delete;
    TypeChannel& operator=(const TypeChannel&) = delete;
    TypeChannel(TypeChannel&&) = delete;
    TypeChannel& operator=(TypeChannel&&) = delete;

    IntrusiveList<ChildEntryBase> completed_list;
    IntrusiveList<NextWaiter> next_waiters;
    std::size_t unretired_available = 0;
    std::size_t retired_available = 0;
    std::size_t retired_reserved = 0;
};

/// Loop-thread lifetime token. A posted infrastructure callback must check this
/// token on the loop, never retain a raw Nursery beyond its admission lifetime.
struct NurseryLifetime {
    Nursery* nursery = nullptr;
};

/// Infrastructure-only ingress token; read exclusively by loop callbacks.
struct NurseryAccess {
    static std::shared_ptr<NurseryLifetime> lifetime(Nursery& nursery) noexcept;
};

/// The nursery's bookkeeping, living in the runner's frame.
///
/// It owns the child entries for as long as their results may still be claimed;
/// execution itself lives in the loop's registry. `active_count` counts the
/// children that have not retired yet, which is what a drain waits for.
struct NurseryState {
    NurseryState(Loop* loop_ptr, CancelScope* parent, NurseryPolicy policy)
        : loop(loop_ptr), supervisor(policy == NurseryPolicy::SUPERVISOR), scope(parent, false) {}

    NurseryState(const NurseryState&) = delete;
    NurseryState& operator=(const NurseryState&) = delete;

    /// Requires a drained nursery: every child retired before the runner
    /// released its bookkeeping, so no entry can hold a live record here.
    ~NurseryState() noexcept {
        assert(all_done() && children.empty() && retired_entry == nullptr && "nursery destroyed before cleanup");
        if (!all_done() || !children.empty() || retired_entry != nullptr) {
            std::terminate();
        }
    }

    void close() noexcept {
        accepting = false;
        lifetime->nursery = nullptr;
    }

    /// Revoke every result before destroying any payload, which may reenter.
    void clear_results() noexcept {
        assert(all_done() && done_waiter == nullptr);
        close();
        for (auto& [tag, ch] : channels) {
            static_cast<void>(tag);
            assert(ch.next_waiters.empty());
            while (ch.completed_list.pop_front() != nullptr) {
            }
            ch.unretired_available = 0;
            ch.retired_available = 0;
            ch.retired_reserved = 0;
        }
        for (auto& entry : children) {
            entry->result()->expire();
            entry->owner = nullptr;
            entry->channel = nullptr;
        }
        for (auto& entry : children) {
            entry->clear_payload(*entry);
        }
        children.clear();
        channels.clear();
        retired_entry.reset();
    }

    /// READY fast paths obey the same structural boundary as parked consumers.
    void validate_consumer(const ExecutionRecord& caller) const {
        if (caller.loop() != loop) {
            throw std::logic_error("nursery results require the owning loop");
        }
        for (const ExecutionRecord* ancestor = &caller; ancestor != nullptr; ancestor = ancestor->parent()) {
            if (ancestor == runner) {
                return;
            }
        }
        throw std::logic_error("nursery results require a structured descendant");
    }

    Loop* loop = nullptr;
    bool supervisor = false;
    bool accepting = true;
    CancelScope scope;
    /// Execution record of the runner frame; the parent of every child.
    ExecutionRecord* runner = nullptr;
    std::vector<std::shared_ptr<ChildEntryBase>> children;
    /// The entry released by the previous discard retirement. Its storage must
    /// outlive the retirement callback, so it is dropped at the next safe point.
    /// One slot is enough: the reaper retires one record at a time.
    std::shared_ptr<ChildEntryBase> retired_entry;
    std::shared_ptr<NurseryLifetime> lifetime = std::make_shared<NurseryLifetime>();
    std::unordered_map<const void*, TypeChannel> channels;
    /// The single drain waiter: it resumes when the last child retires.
    WaitCore* done_waiter = nullptr;
    std::exception_ptr first_error;
    std::size_t active_count = 0;

    [[nodiscard]] bool all_done() const noexcept { return active_count == 0; }

    /// Reserve the entry allocation and its registry slot. Fallible: this is
    /// the preparation an activation performs before it commits.
    template<typename T>
    std::shared_ptr<ChildEntry<T>> prepare_child(const void* tag) {
        auto entry = std::make_shared<ChildEntry<T>>();
        TypeChannel* channel = nullptr;
        if (tag != nullptr) {
            channel = &channels[tag];
        }
        entry->owner = this;
        entry->index = children.size();
        entry->channel = channel;
        // push_back's geometric growth is still preparation: failure leaves no
        // activated child, while reserving size()+1 here would reallocate per spawn.
        children.push_back(std::move(entry));
        if (channel != nullptr) {
            ++channel->unretired_available;
        }
        ++active_count;
        return std::static_pointer_cast<ChildEntry<T>>(children.back());
    }

    /// Terminal role: the child reached final_suspend. Fail-fast bookkeeping
    /// happens here — at termination, not at retirement — so siblings are
    /// cancelled at the same moment as before.
    void child_terminal(ChildEntryBase& entry) noexcept;

    /// Retirement role: the reap transaction destroyed the child's frame and
    /// published its result. The completion queue, the drain count and the
    /// waiters move only now, because only now may anyone consume the result.
    void child_retired(ChildEntryBase& entry) noexcept;

    void wake_next(TypeChannel* ch) noexcept;

    [[nodiscard]] TypeChannel* find_channel(const void* tag) noexcept {
        if (tag == nullptr) {
            return nullptr;
        }
        auto it = channels.find(tag);
        return it == channels.end() ? nullptr : &it->second;
    }

    [[nodiscard]] const TypeChannel* find_channel(const void* tag) const noexcept {
        if (tag == nullptr) {
            return nullptr;
        }
        auto it = channels.find(tag);
        return it == channels.end() ? nullptr : &it->second;
    }

    void unlink_completed(ChildEntryBase& entry) noexcept { entry.completed_hook.unlink(); }

    /// Append a non-cancelled typed entry to its channel's completion queue.
    void link_completed(ChildEntryBase& entry) noexcept {
        if (entry.channel != nullptr && entry.result()->content() != ResultContent::CANCELLED) {
            entry.channel->completed_list.push_back(entry.completed_hook);
        }
    }

    /// Reserve an entry's result and keep its channel counters in sync.
    [[nodiscard]] bool reserve_entry(ChildEntryBase& entry) noexcept {
        if (!entry.result()->reserve()) {
            return false;
        }
        if (entry.channel != nullptr) {
            if (entry.record.phase() == ExecutionPhase::RETIRED) {
                if (entry.result()->content() != ResultContent::CANCELLED) {
                    assert(entry.channel->retired_available > 0);
                    --entry.channel->retired_available;
                    ++entry.channel->retired_reserved;
                }
            } else {
                assert(entry.channel->unretired_available > 0);
                --entry.channel->unretired_available;
            }
        }
        return true;
    }

    /// Release an entry's reservation and keep its channel counters in sync.
    void release_entry_reservation(ChildEntryBase& entry) noexcept {
        entry.result()->release_reservation();
        if (entry.channel != nullptr) {
            if (entry.record.phase() == ExecutionPhase::RETIRED) {
                if (entry.result()->content() != ResultContent::CANCELLED) {
                    assert(entry.channel->retired_reserved > 0);
                    --entry.channel->retired_reserved;
                    ++entry.channel->retired_available;
                }
            } else {
                ++entry.channel->unretired_available;
            }
        }
    }

    /// Claim the oldest completed child of type `tag`, in retirement order, and
    /// reserve its result for this consumer without changing its queue position.
    /// Amortized O(1): checks the channel's retired_available count first and
    /// only touches entries of type `tag`.
    ChildEntryBase* claim_completed(const void* tag) noexcept {
        TypeChannel* ch = find_channel(tag);
        if (ch == nullptr || ch->retired_available == 0) {
            return nullptr;
        }
        ChildEntryBase* entry = ch->completed_list.front();
        while (entry != nullptr) {
            ChildEntryBase* const next = entry->completed_hook.next();
            if (entry->available() && reserve_entry(*entry)) {
                return entry;
            }
            entry = next;
        }
        return nullptr;
    }

    /// True while some matching result may still become claimable by a parked
    /// waiter, so that waiter stays parked instead of being told it is exhausted.
    /// Strict O(1) via per-type channel counters.
    [[nodiscard]] bool has_pending(const void* tag) const noexcept {
        const TypeChannel* ch = find_channel(tag);
        return ch != nullptr && (ch->unretired_available > 0 || ch->retired_reserved > 0);
    }

    /// Return a reservation without changing the original publication order.
    /// Claimed entries stay linked until consumption, so no reinsertion is needed.
    /// Handing the reservation back makes the result claimable again, so the
    /// waiters that were told to keep waiting for it are woken here.
    void release_claim(ChildEntryBase& entry) noexcept {
        if (entry.owner == nullptr) {
            return;
        }
        if (entry.result()->consumption() == ResultConsumption::RESERVED) {
            release_entry_reservation(entry);
            wake_next(entry.channel);
        }
    }

    /// Link a parked next<T>() waiter into its type channel's wait list.
    void add_next_waiter(NextWaiter& waiter) noexcept {
        TypeChannel* ch = find_channel(waiter.type_tag);
        assert(ch != nullptr && "parking next<T>() waiter requires an existing type channel");
        if (ch == nullptr) {
            std::terminate();
        }
        ch->next_waiters.push_front(waiter.hook);
    }

    /// Unlink a waiter; idempotent, because a woken waiter leaves the list once
    /// and its own cancellation leaves it again.
    void remove_next_waiter(NextWaiter& waiter) noexcept { waiter.hook.unlink(); }

    /// Drop a consumed entry from the nursery. The frame is already gone — the
    /// reap transaction destroyed it — so this only releases bookkeeping and the
    /// last handle on the entry's storage.
    void retire(ChildEntryBase& entry) noexcept {
        assert(entry.owner == this && "retiring an entry that is not owned here");
        TypeChannel* const ch = entry.channel;
        if (ch != nullptr && entry.result()->content() != ResultContent::CANCELLED) {
            assert(ch->retired_reserved > 0);
            --ch->retired_reserved;
        }
        // The registry owns this entry through payload cleanup; erase_entry()
        // takes its index before dropping that owner and never touches it after.
        unlink_completed(entry);
        entry.owner = nullptr;
        entry.channel = nullptr;
        entry.clear_payload(entry);
        erase_entry(entry);
        // The result a parked next<T>() waiter was waiting for is gone for good:
        // a consumed reservation can have been the last one, so its exhaustion
        // answer has to be delivered here instead of being waited on.
        wake_next(ch);
    }

    /// A discarded child has no consumer. Keep its storage alive through the
    /// current retirement callback, then release it at the next safe point.
    void retire_discard(ChildEntryBase& entry) noexcept {
        std::shared_ptr<ChildEntryBase> keep = std::move(children[entry.index]);
        retire(entry);
        retired_entry = std::move(keep);  // shared_ptr move: no allocation
    }

    void erase_entry(ChildEntryBase& entry) noexcept {
        const std::size_t index = entry.index;
        if (index + 1 != children.size()) {
            children[index] = std::move(children.back());
            children[index]->index = index;
        }
        children.pop_back();
    }

    /// Only unobserved supervised failures remain here: an observed result
    /// retired its entry, and a failed discard child is deliberately retained
    /// for exit. Allocates, so it is called outside the reap transaction.
    [[nodiscard]] std::vector<std::exception_ptr> unobserved_errors() const {
        std::vector<std::exception_ptr> errors;
        for (const auto& entry : children) {
            if (entry->failed()) {
                errors.push_back(entry->result()->error());
            }
        }
        return errors;
    }
};

/// Exception-safe release of a claimed entry: bookkeeping is dropped even when
/// moving the payload out throws.
struct ConsumedEntry {
    ChildEntryBase& entry;

    ~ConsumedEntry() noexcept {
        if (entry.owner != nullptr) {
            entry.owner->retire(entry);
        }
    }
};

inline void NurseryState::wake_next(TypeChannel* ch) noexcept {
    if (ch == nullptr) {
        return;
    }
    NextWaiter* waiter = ch->next_waiters.front();
    while (waiter != nullptr) {
        NextWaiter* const next = waiter->hook.next();
        if (waiter->try_satisfy != nullptr) {
            if (!waiter->try_satisfy(*waiter)) {
                // No matching result is available, but a producer remains.
                // No result became available: later waiters of this type fail too.
                // Exhaustion returns true, so every exhausted waiter still wakes.
                return;
            }
        }
        waiter = next;
    }
}

inline void NurseryState::child_terminal(ChildEntryBase& entry) noexcept {
    // Only the first defect cancels siblings; a cancelled child is not a defect.
    if (!supervisor && !first_error && entry.failed()) {
        first_error = entry.result()->error();
        close();
        ScopeAccess::cancel(scope, CancelCause::REQUESTED);
    }
}

inline void NurseryState::child_retired(ChildEntryBase& entry) noexcept {
    // The reaper no longer refers to the entry released by the previous
    // retirement, so this is the first safe point to drop it.
    retired_entry.reset();
    --active_count;
    TypeChannel* const ch = entry.channel;
    if (ch != nullptr) {
        const auto consumption = entry.result()->consumption();
        if (consumption == ResultConsumption::AVAILABLE) {
            assert(ch->unretired_available > 0);
            --ch->unretired_available;
            if (entry.result()->content() != ResultContent::CANCELLED) {
                ++ch->retired_available;
            }
        } else if (consumption == ResultConsumption::RESERVED &&
                   entry.result()->content() != ResultContent::CANCELLED) {
            ++ch->retired_reserved;
        }
    }
    if (WaitOperation* waiter = std::exchange(entry.join_waiter, nullptr); waiter != nullptr) {
        waiter->event_ready();
    }
    if (entry.is_discard() && !entry.failed()) {
        // A discarded outcome nobody may claim: release its bookkeeping, but
        // keep the entry alive until the retirement callback has returned.
        retire_discard(entry);
    } else {
        link_completed(entry);
        // A cancelled result still counts as retirement: typed waiters must
        // re-check and either claim the next result or report exhaustion.
        wake_next(ch);
    }
    if (done_waiter != nullptr && all_done()) {
        std::exchange(done_waiter, nullptr)->event_ready();
    }
}

/// Terminal notification of a nursery child: fail-fast bookkeeping only. It runs
/// from final_suspend, while the frame still exists; `entry.owner` is valid
/// because an entry is only released after its result was consumed or the
/// nursery exited, both of which need the result first.
inline void nursery_child_terminal(void* context, ExecutionRecord&) noexcept {
    auto& entry = *static_cast<ChildEntryBase*>(context);
    entry.owner->child_terminal(entry);
}

/// Retirement notification of a nursery child: the result is published, so the
/// completion queue, the drain count and the waiters may move now.
///
/// A discarded entry is kept alive by NurseryState::retired_entry until the next
/// safe point; the reaper takes no lease, and this callback may drop its
/// ownership.
inline void nursery_child_retired(void* context, ExecutionRecord&) noexcept {
    auto& entry = *static_cast<ChildEntryBase*>(context);
    entry.owner->child_retired(entry);
}

/// Internal drain is intentionally not a cancellation checkpoint. Children must
/// finish before their owner or borrowed outer resources can be destroyed.
struct AllDoneAwaitable {
    NurseryState* state = nullptr;
    WaitCore wait{};

    bool await_ready() const noexcept { return state->all_done(); }

    template<typename Promise>
    void await_suspend(std::coroutine_handle<Promise> handle) noexcept {
        assert(state->done_waiter == nullptr && "only one nursery drain may be active");
        if (state->done_waiter != nullptr) {
            std::terminate();
        }
        wait.begin(*handle.promise().exec);
        state->done_waiter = &wait;
        wait.commit_suspend();
    }

    void await_resume() noexcept {
        if (wait.started()) {
            wait.begin_resume();
            wait.finish();
        }
    }
};

}  // namespace coro::detail
#endif  // YADDNSC_CORO_DETAIL_NURSERY_STATE_HPP
