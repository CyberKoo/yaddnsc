// Coroutine runtime — scope-owned child entries and the nursery's bookkeeping.
#ifndef YADDNSC_CORO_DETAIL_NURSERY_STATE_HPP
#define YADDNSC_CORO_DETAIL_NURSERY_STATE_HPP

#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "coro/cancel_scope.h"
#include "coro/detail/execution_record.hpp"
#include "coro/detail/intrusive_list.hpp"
#include "coro/detail/promise_base.h"
#include "coro/detail/result_state.hpp"
#include "coro/detail/wait_operation.hpp"
#include "coro/fwd.h"

namespace coro::detail {

template<typename T>
struct TypeTag {
    static constexpr int VALUE = 0;
};

class NurseryState;
struct ChildEntryBase;
struct NextWaiter;
class TypeChannel;

/// One nursery child: its execution record and its result slot share a single
/// allocation, so the frame's owner and its outcome live and die together.
struct ChildEntryBase {
    ChildEntryBase() noexcept { completed_hook.bind(*this); }

    ChildEntryBase(const ChildEntryBase&) = delete;
    ChildEntryBase& operator=(const ChildEntryBase&) = delete;

    ExecutionRecord record;
    NurseryState* owner = nullptr;
    void (*clear_payload)(ChildEntryBase&) noexcept = nullptr;
    std::size_t index = 0;
    TypeChannel* channel = nullptr;
    WaitOperation* join_waiter = nullptr;
    IntrusiveHook<ChildEntryBase> completed_hook;

    [[nodiscard]] bool is_discard() const noexcept { return channel == nullptr; }

    [[nodiscard]] ResultStateBase* result() const noexcept { return record.result(); }

    [[nodiscard]] bool available() const noexcept { return result()->consumption() == ResultConsumption::AVAILABLE; }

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

    [[nodiscard]] ResultState<T>& outcome() noexcept { return typed_result; }
};

/// One parked next<T>() waiter. Composed privately inside NextAwaitable<T>.
struct NextWaiter {
    NextWaiter() noexcept { hook.bind(*this); }

    NextWaiter(const NextWaiter&) = delete;
    NextWaiter& operator=(const NextWaiter&) = delete;
    NextWaiter(NextWaiter&&) = delete;
    NextWaiter& operator=(NextWaiter&&) = delete;

    IntrusiveHook<NextWaiter> hook;
    const void* type_tag = nullptr;
    void* owner = nullptr;
    bool (*try_satisfy)(void*) noexcept = nullptr;
};

/// Per-type completion queue, waiter list, and O(1) availability counters.
/// Stored in a node-based map so channel addresses remain stable across spawns.
class TypeChannel {
public:
    TypeChannel() noexcept = default;
    TypeChannel(const TypeChannel&) = delete;
    TypeChannel& operator=(const TypeChannel&) = delete;
    TypeChannel(TypeChannel&&) = delete;
    TypeChannel& operator=(TypeChannel&&) = delete;

    void on_spawn() noexcept { ++unretired_available_; }

    void on_retired(ResultConsumption consumption, ResultContent content) noexcept;
    void on_reserved(ExecutionPhase phase, ResultContent content) noexcept;
    void on_unreserved(ExecutionPhase phase, ResultContent content) noexcept;
    void on_consumed(ResultContent content) noexcept;
    void clear() noexcept;
    void wake_waiters() noexcept;

    void push_completed(ChildEntryBase& entry) noexcept { completed_list_.push_back(entry.completed_hook); }

    void add_waiter(NextWaiter& waiter) noexcept { next_waiters_.push_front(waiter.hook); }

    [[nodiscard]] ChildEntryBase* first_completed() noexcept { return completed_list_.front(); }

    [[nodiscard]] bool has_retired_available() const noexcept { return retired_available_ > 0; }

    [[nodiscard]] bool has_pending() const noexcept { return unretired_available_ > 0 || retired_reserved_ > 0; }

private:
    IntrusiveList<ChildEntryBase> completed_list_;
    IntrusiveList<NextWaiter> next_waiters_;
    std::size_t unretired_available_ = 0;
    std::size_t retired_available_ = 0;
    std::size_t retired_reserved_ = 0;
};

/// Loop-thread lifetime token.
struct NurseryLifetime {
    Nursery* nursery = nullptr;
};

/// Infrastructure-only ingress token; read exclusively by loop callbacks.
struct NurseryAccess {
    static std::shared_ptr<NurseryLifetime> lifetime(Nursery& nursery) noexcept;
};

/// Encapsulated nursery bookkeeping, living in the runner's frame.
class NurseryState {
public:
    NurseryState(Loop* loop_ptr, CancelScope* parent, ExecutionRecord& runner_record, NurseryPolicy policy);
    ~NurseryState() noexcept;

    NurseryState(const NurseryState&) = delete;
    NurseryState& operator=(const NurseryState&) = delete;
    NurseryState(NurseryState&&) = delete;
    NurseryState& operator=(NurseryState&&) = delete;

    void bind_nursery(Nursery& nursery) noexcept { lifetime_->nursery = &nursery; }

    void close() noexcept;
    void clear_results() noexcept;
    void validate_consumer(const ExecutionRecord& caller) const;

    void on_body_failed(const std::exception_ptr& error, bool cancelled) noexcept;
    void arm_done_waiter(WaitCore& waiter) noexcept;

    [[nodiscard]] Loop* loop() const noexcept { return loop_; }

    [[nodiscard]] ExecutionRecord* runner() const noexcept { return runner_; }

    [[nodiscard]] CancelScope& scope() noexcept { return scope_; }

    [[nodiscard]] const CancelScope& scope() const noexcept { return scope_; }

    [[nodiscard]] bool is_supervisor() const noexcept { return supervisor_; }

    [[nodiscard]] bool accepting() const noexcept { return accepting_; }

    [[nodiscard]] bool all_done() const noexcept { return active_count_ == 0; }

    [[nodiscard]] const std::exception_ptr& first_error() const noexcept { return first_error_; }

    [[nodiscard]] std::shared_ptr<NurseryLifetime> lifetime() const noexcept { return lifetime_; }

    template<typename T>
    std::shared_ptr<ChildEntry<T>> prepare_child(const void* tag) {
        auto entry = std::make_shared<ChildEntry<T>>();
        TypeChannel* channel = nullptr;
        if (tag != nullptr) {
            channel = &channels_[tag];
        }
        entry->owner = this;
        entry->index = children_.size();
        entry->channel = channel;
        children_.push_back(entry);
        if (channel != nullptr) {
            channel->on_spawn();
        }
        ++active_count_;
        return entry;
    }

    ChildEntry<void>& prepare_discard_child() {
        auto entry = std::make_shared<ChildEntry<void>>();
        ChildEntry<void>& ref = *entry;
        entry->owner = this;
        entry->index = children_.size();
        entry->channel = nullptr;
        children_.push_back(std::move(entry));
        ++active_count_;
        return ref;
    }

    void child_terminal(ChildEntryBase& entry) noexcept;
    void child_retired(ChildEntryBase& entry) noexcept;
    void wake_next(TypeChannel* ch) noexcept;

    [[nodiscard]] bool reserve_entry(ChildEntryBase& entry) noexcept;
    void release_entry_reservation(ChildEntryBase& entry) noexcept;
    ChildEntryBase* claim_completed(const void* tag) noexcept;
    [[nodiscard]] bool has_pending(const void* tag) const noexcept;
    void release_claim(ChildEntryBase& entry) noexcept;

    void add_next_waiter(NextWaiter& waiter) noexcept;
    static void remove_next_waiter(NextWaiter& waiter) noexcept;

    void retire(ChildEntryBase& entry) noexcept;
    [[nodiscard]] std::vector<std::exception_ptr> unobserved_errors() const;

private:
    [[nodiscard]] TypeChannel* find_channel(const void* tag) noexcept;
    [[nodiscard]] const TypeChannel* find_channel(const void* tag) const noexcept;

    static void unlink_completed(ChildEntryBase& entry) noexcept;
    static void link_completed(ChildEntryBase& entry) noexcept;

    void retire_discard(ChildEntryBase& entry) noexcept;
    void erase_entry(ChildEntryBase& entry) noexcept;

    Loop* loop_ = nullptr;
    bool supervisor_ = false;
    bool accepting_ = true;
    CancelScope scope_;
    ExecutionRecord* runner_ = nullptr;
    std::vector<std::shared_ptr<ChildEntryBase>> children_;
    std::shared_ptr<ChildEntryBase> retired_entry_;
    std::shared_ptr<NurseryLifetime> lifetime_ = std::make_shared<NurseryLifetime>();
    std::unordered_map<const void*, TypeChannel> channels_;
    WaitCore* done_waiter_ = nullptr;
    std::exception_ptr first_error_;
    std::size_t active_count_ = 0;
};

/// Exception-safe release of a claimed entry.
struct ConsumedEntry {
    ChildEntryBase& entry;

    explicit ConsumedEntry(ChildEntryBase& target) noexcept : entry(target) {}

    ConsumedEntry(const ConsumedEntry&) = delete;
    ConsumedEntry& operator=(const ConsumedEntry&) = delete;
    ConsumedEntry(ConsumedEntry&&) = delete;
    ConsumedEntry& operator=(ConsumedEntry&&) = delete;

    ~ConsumedEntry() noexcept {
        if (entry.owner != nullptr) {
            entry.owner->retire(entry);
        }
    }
};

inline void nursery_child_terminal(void* context, ExecutionRecord&) noexcept {
    auto& entry = *static_cast<ChildEntryBase*>(context);
    entry.owner->child_terminal(entry);
}

inline void nursery_child_retired(void* context, ExecutionRecord&) noexcept {
    auto& entry = *static_cast<ChildEntryBase*>(context);
    entry.owner->child_retired(entry);
}

/// Internal drain is intentionally not a cancellation checkpoint.
struct AllDoneAwaitable {
    NurseryState* state = nullptr;
    WaitCore wait{};

    bool await_ready() const noexcept { return state->all_done(); }

    template<typename Promise>
    void await_suspend(std::coroutine_handle<Promise> handle) noexcept {
        wait.begin(*handle.promise().exec);
        state->arm_done_waiter(wait);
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
