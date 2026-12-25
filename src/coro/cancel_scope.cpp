//
// Coroutine runtime — cancel scope implementation.
//

#include "cancel_scope.h"

#include <cassert>
#include <exception>

#include "coro/cancelled.h"
#include "coro/detail/access.h"
#include "coro/detail/wait_operation.hpp"

namespace coro {

CancelScope::CancelScope(detail::ScopeConstructKey, CancelScope* parent, bool shielded) noexcept
    : parent_(parent), shielded_(shielded) {
    sibling_hook_.bind(*this);
    if (parent_ != nullptr) {
        parent_->children_.push_back(sibling_hook_);
    }
}

CancelScope::~CancelScope() noexcept {
    // An armed subscription outlives its scope only if its owner died with the
    // wait still parked; the scope would then keep a link into released storage.
    const bool orphaned = !subscriptions_.empty();
    assert(!orphaned && "cancel scope destroyed while a subscription is still armed");
    if (orphaned) {
        std::terminate();
    }
    const bool has_children = !children_.empty();
    assert(!has_children && "cancel scope destroyed before its children");
    if (has_children) {
        std::terminate();  // live nodes would retain dangling tree/subscription links
    }
    sibling_hook_.unlink();
}

bool CancelScope::cancelled() const noexcept {
    for (const CancelScope* scope = this; scope != nullptr; scope = scope->parent_) {
        if (scope->cancelled_) {
            return true;
        }
        if (scope->shielded_) {
            return false;
        }
    }
    return false;
}

const CancelScope* CancelScope::cancellation_origin() const noexcept {
    const CancelScope* origin = nullptr;
    for (const CancelScope* scope = this; scope != nullptr; scope = scope->parent_) {
        if (scope->cancelled_) {
            origin = scope;
        }
        if (scope->shielded_) {
            break;
        }
    }
    return origin;
}

void CancelScope::throw_if_cancelled() const {
    if (const CancelScope* origin = cancellation_origin()) {
        throw Cancelled{origin};
    }
}

bool CancelScope::absorbs(const Cancelled& error) const noexcept {
    return error.origin_ == this && cancellation_origin() == this;
}

void CancelScope::rethrow_unabsorbed(const Cancelled& error) const {
    if (!shielded_ && parent_ != nullptr) {
        parent_->throw_if_cancelled();
    }
    if (error.origin_ == this) {
        throw Cancelled{nullptr};
    }
    throw error;
}

void CancelScope::add_subscriber(detail::CancelSubscription& subscription) noexcept {
    assert(!subscription.armed() && "cancellation subscription already armed");
    // Push front: a callback may walk the remaining chain, and cancellation
    // order across scopes stays registration order within one scope.
    subscriptions_.push_front(subscription.hook_);
}

void CancelScope::cancel(detail::CancelCause cause) noexcept {
    if (cancelled_) {
        return;
    }
    timed_out_ = cause == detail::CancelCause::TIMEOUT;
    cancelled_ = true;
    wake_subtree();
}

void CancelScope::wake_subtree() noexcept {
    CancelScope* scope = this;
    for (;;) {
        scope->wake_subscriptions();
        CancelScope* child = scope->children_.front();
        while (child != nullptr && child->shielded_) {
            child = child->sibling_hook_.next();
        }
        if (child != nullptr) {
            scope = child;
            continue;
        }
        // Walk back up without a recursion stack, skipping shielded siblings
        // and never crossing the initiating scope's subtree boundary.
        while (scope != this) {
            CancelScope* sibling = scope->sibling_hook_.next();
            while (sibling != nullptr && sibling->shielded_) {
                sibling = sibling->sibling_hook_.next();
            }
            if (sibling != nullptr) {
                scope = sibling;
                break;
            }
            scope = scope->parent_;
        }
        if (scope == this) {
            return;
        }
    }
}

void CancelScope::wake_subscriptions() noexcept {
    // Pop → notify → pop. A callback may legally disarm other subscriptions
    // (CancelObserver, an event adapter dropping its own registration), so no
    // cursor may be cached across it: every step re-reads the head of the chain.
    while (detail::CancelSubscription* subscription = subscriptions_.pop_front()) {
        subscription->notify();
    }
}

void CancelScope::cancel() noexcept {
    cancel(detail::CancelCause::REQUESTED);
}

namespace detail {

void link_subscription(CancelScope& scope, CancelSubscription& subscription) noexcept {
    scope.add_subscriber(subscription);
}

}  // namespace detail

}  // namespace coro
