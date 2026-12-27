//
// Coroutine runtime — non-template NurseryState and TypeChannel implementation.
//

#include "nursery_state.hpp"

#include <cassert>
#include <exception>
#include <stdexcept>
#include <utility>

#include "coro/detail/access.h"

namespace coro::detail {

void TypeChannel::clear() noexcept {
    assert(next_waiters_.empty());
    while (completed_list_.pop_front() != nullptr) {
    }
    unretired_available_ = 0;
    retired_available_ = 0;
    retired_reserved_ = 0;
}

void TypeChannel::on_retired(const ResultConsumption consumption, const ResultContent content) noexcept {
    if (consumption == ResultConsumption::AVAILABLE) {
        assert(unretired_available_ > 0);
        --unretired_available_;
        if (content != ResultContent::CANCELLED) {
            ++retired_available_;
        }
    } else if (consumption == ResultConsumption::RESERVED && content != ResultContent::CANCELLED) {
        ++retired_reserved_;
    }
}

void TypeChannel::on_reserved(const ExecutionPhase phase, const ResultContent content) noexcept {
    if (phase == ExecutionPhase::RETIRED) {
        if (content != ResultContent::CANCELLED) {
            assert(retired_available_ > 0);
            --retired_available_;
            ++retired_reserved_;
        }
    } else {
        assert(unretired_available_ > 0);
        --unretired_available_;
    }
}

void TypeChannel::on_unreserved(const ExecutionPhase phase, const ResultContent content) noexcept {
    if (phase == ExecutionPhase::RETIRED) {
        if (content != ResultContent::CANCELLED) {
            assert(retired_reserved_ > 0);
            --retired_reserved_;
            ++retired_available_;
        }
    } else {
        ++unretired_available_;
    }
}

void TypeChannel::on_consumed(const ResultContent content) noexcept {
    if (content != ResultContent::CANCELLED) {
        assert(retired_reserved_ > 0);
        --retired_reserved_;
    }
}

void TypeChannel::wake_waiters() noexcept {
    NextWaiter* waiter = next_waiters_.front();
    while (waiter != nullptr) {
        NextWaiter* const next = waiter->hook.next();
        if (waiter->try_satisfy != nullptr) {
            if (!waiter->try_satisfy(waiter->owner)) {
                return;
            }
        }
        waiter = next;
    }
}

NurseryState::NurseryState(Loop* loop_ptr, CancelScope* parent, ExecutionRecord& runner_record, NurseryPolicy policy)
    : loop_(loop_ptr), supervisor_(policy == NurseryPolicy::SUPERVISOR),
      scope_(ScopeAccess::construct_key(), parent, false), runner_(&runner_record) {}

NurseryState::~NurseryState() noexcept {
    assert(all_done() && children_.empty() && retired_entry_ == nullptr && "nursery destroyed before cleanup");
    if (!all_done() || !children_.empty() || retired_entry_ != nullptr) {
        std::terminate();
    }
}

void NurseryState::close() noexcept {
    accepting_ = false;
    lifetime_->nursery = nullptr;
}

void NurseryState::on_body_failed(const std::exception_ptr& error, const bool cancelled) noexcept {
    if (!supervisor_ && !cancelled && !first_error_) {
        first_error_ = error;
    }
    scope_.cancel();
}

void NurseryState::arm_done_waiter(WaitCore& waiter) noexcept {
    assert(done_waiter_ == nullptr && "only one nursery drain may be active");
    if (done_waiter_ != nullptr) {
        std::terminate();
    }
    done_waiter_ = &waiter;
}

void NurseryState::clear_results() noexcept {
    assert(all_done() && done_waiter_ == nullptr);
    close();
    for (auto& [tag, ch] : channels_) {
        static_cast<void>(tag);
        ch.clear();
    }
    for (const auto& entry : children_) {
        entry->result()->expire();
        entry->owner = nullptr;
        entry->channel = nullptr;
    }
    for (const auto& entry : children_) {
        entry->clear_payload(*entry);
    }
    children_.clear();
    channels_.clear();
    retired_entry_.reset();
}

void NurseryState::validate_consumer(const ExecutionRecord& caller) const {
    if (caller.loop() != loop_) {
        throw std::logic_error("nursery results require the owning loop");
    }
    for (const ExecutionRecord* ancestor = &caller; ancestor != nullptr; ancestor = ancestor->parent()) {
        if (ancestor == runner_) {
            return;
        }
    }
    throw std::logic_error("nursery results require a structured descendant");
}

TypeChannel* NurseryState::find_channel(const void* tag) noexcept {
    if (tag == nullptr) {
        return nullptr;
    }
    auto it = channels_.find(tag);
    return it == channels_.end() ? nullptr : &it->second;
}

const TypeChannel* NurseryState::find_channel(const void* tag) const noexcept {
    if (tag == nullptr) {
        return nullptr;
    }
    auto it = channels_.find(tag);
    return it == channels_.end() ? nullptr : &it->second;
}

void NurseryState::unlink_completed(ChildEntryBase& entry) noexcept {
    entry.completed_hook.unlink();
}

void NurseryState::link_completed(ChildEntryBase& entry) noexcept {
    if (entry.channel != nullptr && entry.result()->content() != ResultContent::CANCELLED) {
        entry.channel->push_completed(entry);
    }
}

bool NurseryState::reserve_entry(ChildEntryBase& entry) noexcept {
    if (!entry.result()->reserve()) {
        return false;
    }
    if (entry.channel != nullptr) {
        entry.channel->on_reserved(entry.record.phase(), entry.result()->content());
    }
    return true;
}

void NurseryState::release_entry_reservation(ChildEntryBase& entry) noexcept {
    entry.result()->release_reservation();
    if (entry.channel != nullptr) {
        entry.channel->on_unreserved(entry.record.phase(), entry.result()->content());
    }
}

ChildEntryBase* NurseryState::claim_completed(const void* tag) noexcept {
    TypeChannel* ch = find_channel(tag);
    if (ch == nullptr || !ch->has_retired_available()) {
        return nullptr;
    }
    ChildEntryBase* entry = ch->first_completed();
    while (entry != nullptr) {
        ChildEntryBase* const next = entry->completed_hook.next();
        if (entry->available() && reserve_entry(*entry)) {
            return entry;
        }
        entry = next;
    }
    return nullptr;
}

bool NurseryState::has_pending(const void* tag) const noexcept {
    const TypeChannel* ch = find_channel(tag);
    return ch != nullptr && ch->has_pending();
}

void NurseryState::release_claim(ChildEntryBase& entry) noexcept {
    if (entry.owner == nullptr) {
        return;
    }
    if (entry.result()->consumption() == ResultConsumption::RESERVED) {
        release_entry_reservation(entry);
        wake_next(entry.channel);
    }
}

void NurseryState::add_next_waiter(NextWaiter& waiter) noexcept {
    TypeChannel* ch = find_channel(waiter.type_tag);
    assert(ch != nullptr && "parking next<T>() waiter requires an existing type channel");
    if (ch == nullptr) {
        std::terminate();
    }
    ch->add_waiter(waiter);
}

void NurseryState::remove_next_waiter(NextWaiter& waiter) noexcept {
    waiter.hook.unlink();
}

void NurseryState::retire(ChildEntryBase& entry) noexcept {
    assert(entry.owner == this && "retiring an entry that is not owned here");
    TypeChannel* const ch = entry.channel;
    if (ch != nullptr) {
        ch->on_consumed(entry.result()->content());
    }
    unlink_completed(entry);
    entry.owner = nullptr;
    entry.channel = nullptr;
    entry.clear_payload(entry);
    erase_entry(entry);
    wake_next(ch);
}

void NurseryState::retire_discard(ChildEntryBase& entry) noexcept {
    std::shared_ptr<ChildEntryBase> keep = std::move(children_[entry.index]);
    retire(entry);
    retired_entry_ = std::move(keep);
}

void NurseryState::erase_entry(ChildEntryBase& entry) noexcept {
    const std::size_t index = entry.index;
    if (index + 1 != children_.size()) {
        children_[index] = std::move(children_.back());
        children_[index]->index = index;
    }
    children_.pop_back();
}

std::vector<std::exception_ptr> NurseryState::unobserved_errors() const {
    std::vector<std::exception_ptr> errors;
    for (const auto& entry : children_) {
        if (entry->failed()) {
            errors.push_back(entry->result()->error());
        }
    }
    return errors;
}

void NurseryState::wake_next(TypeChannel* ch) noexcept {
    if (ch != nullptr) {
        ch->wake_waiters();
    }
}

void NurseryState::child_terminal(ChildEntryBase& entry) noexcept {
    if (!supervisor_ && !first_error_ && entry.failed()) {
        first_error_ = entry.result()->error();
        close();
        scope_.cancel();
    }
}

void NurseryState::child_retired(ChildEntryBase& entry) noexcept {
    retired_entry_.reset();
    --active_count_;
    TypeChannel* const ch = entry.channel;
    if (ch != nullptr) {
        ch->on_retired(entry.result()->consumption(), entry.result()->content());
    }
    if (WaitOperation* waiter = std::exchange(entry.join_waiter, nullptr); waiter != nullptr) {
        waiter->event_ready();
    }
    if (entry.is_discard() && !entry.failed()) {
        retire_discard(entry);
    } else {
        link_completed(entry);
        wake_next(ch);
    }
    if (done_waiter_ != nullptr && all_done()) {
        std::exchange(done_waiter_, nullptr)->event_ready();
    }
}

}  // namespace coro::detail
