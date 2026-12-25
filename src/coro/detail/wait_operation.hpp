//
// Coroutine runtime — the wait protocol: one subscription, one resume arbitration.
//
// A wait is two separable facts. `CancelSubscription` is the only way to observe a
// scope's cancellation: it owns the membership and the one-shot notification, and
// it knows nothing about frames. `WaitOperation` composes `WaitCore` and
// `CancelSubscription` to arbitrate a single wait's resume without permitting
// upcasts to `WaitCore` that could bypass subscription disarming.
//
// Thread safety: loop thread only. Cross-thread producers (an offload worker)
// publish through their own inbox node and touch none of this.
//

#ifndef YADDNSC_CORO_DETAIL_WAIT_OPERATION_HPP
#define YADDNSC_CORO_DETAIL_WAIT_OPERATION_HPP

#include <cassert>
#include <exception>

#include "coro/cancel_scope.h"
#include "coro/detail/intrusive_list.hpp"
#include "coro/fwd.h"

namespace coro::detail {

class CancelSubscription;
class ExecutionRecord;

/// Why a scope was cancelled. Only TIMEOUT is observable through the scope.
enum class CancelCause { REQUESTED, TIMEOUT };

/// What a cancelled wait must do with the resume entitlement.
enum class CancelAction { RESUME, WAIT_EXTERNAL };

/// Queue an execution for resumption. Defined out-of-line in loop.cpp so this
/// header stays self-contained and independent of Loop.
void schedule_resume(ExecutionRecord& record) noexcept;

/// Link a subscription into a scope's waiter chain. Defined out-of-line in
/// cancel_scope.cpp so this header stays self-contained.
void link_subscription(CancelScope& scope, CancelSubscription& subscription) noexcept;

/// The only subscription to a scope's cancellation.
class CancelSubscription {
public:
    CancelSubscription() noexcept { hook_.bind(*this); }

    ~CancelSubscription() noexcept {
        assert(!armed() && "cancelling subscription destroyed while still armed");
        if (armed()) {
            std::terminate();
        }
    }

    CancelSubscription(const CancelSubscription&) = delete;
    CancelSubscription& operator=(const CancelSubscription&) = delete;
    CancelSubscription(CancelSubscription&&) = delete;
    CancelSubscription& operator=(CancelSubscription&&) = delete;

    /// Arm on `scope`. A scope that is already cancelled notifies inline once and
    /// leaves this unarmed. Never throws and never allocates.
    void arm(CancelScope& scope, void* context, CancelAction (*on_cancel)(void*) noexcept) noexcept {
        const bool valid = !armed() && on_cancel != nullptr;
        assert(valid && "invalid cancellation subscription arm");
        if (!valid) {
            std::terminate();
        }
        context_ = context;
        on_cancel_ = on_cancel;
        if (scope.cancelled()) {
            on_cancel_(context);
            return;
        }
        link_subscription(scope, *this);
    }

    /// Revoke the subscription. Idempotent.
    void disarm() noexcept { hook_.unlink(); }

    /// True while linked to a scope.
    [[nodiscard]] bool armed() const noexcept { return hook_.linked(); }

private:
    friend class ::coro::CancelScope;

    void notify() noexcept {
        assert(on_cancel_ != nullptr && "armed subscription without a callback");
        if (on_cancel_ != nullptr) {
            on_cancel_(context_);
        }
    }

    IntrusiveHook<CancelSubscription> hook_;
    void* context_ = nullptr;
    CancelAction (*on_cancel_)(void*) noexcept = nullptr;
};

/// Where one wait stands.
enum class WaitPhase { IDLE, ARMING, PARKED, QUEUED, RESUMING, FINISHED };

/// Resume arbitration for exactly one wait (non-cancellable base primitive).
class WaitCore {
public:
    WaitCore() = default;

    WaitCore(const WaitCore&) = delete;
    WaitCore& operator=(const WaitCore&) = delete;
    WaitCore(WaitCore&&) = delete;
    WaitCore& operator=(WaitCore&&) = delete;

    void begin(ExecutionRecord& waiter) noexcept {
        assert(phase_ == WaitPhase::IDLE && "a wait operation is single-shot");
        waiter_ = &waiter;
        phase_ = WaitPhase::ARMING;
    }

    void event_ready() noexcept { claim_resume(); }

    void commit_suspend() noexcept {
        assert(phase_ == WaitPhase::ARMING && "commit outside ARMING");
        phase_ = WaitPhase::PARKED;
        if (ready_) {
            queue();
        }
    }

    void begin_resume() noexcept {
        assert(phase_ == WaitPhase::QUEUED || phase_ == WaitPhase::PARKED);
        phase_ = WaitPhase::RESUMING;
    }

    void finish() noexcept {
        assert(phase_ == WaitPhase::RESUMING && "finishing a wait before resume");
        waiter_ = nullptr;
        phase_ = WaitPhase::FINISHED;
    }

    void rollback() noexcept {
        assert(phase_ == WaitPhase::ARMING && "rollback outside ARMING");
        waiter_ = nullptr;
        ready_ = false;
        phase_ = WaitPhase::IDLE;
    }

    [[nodiscard]] bool started() const noexcept { return phase_ != WaitPhase::IDLE; }

    [[nodiscard]] bool resume_pending() const noexcept { return phase_ == WaitPhase::QUEUED; }

private:
    friend class WaitOperation;

    void claim_resume() noexcept {
        if (phase_ == WaitPhase::ARMING) {
            ready_ = true;
        } else if (phase_ == WaitPhase::PARKED) {
            queue();
        }
    }

    void queue() noexcept {
        assert(waiter_ != nullptr && "queueing a wait without a resume target");
        phase_ = WaitPhase::QUEUED;
        schedule_resume(*waiter_);
    }

    ExecutionRecord* waiter_ = nullptr;
    WaitPhase phase_ = WaitPhase::IDLE;
    bool ready_ = false;
};

/// The cancellable wait: composes WaitCore privately alongside CancelSubscription
/// so callers cannot upcast to WaitCore and bypass subscription disarming.
class WaitOperation {
public:
    WaitOperation() noexcept = default;

    WaitOperation(const WaitOperation&) = delete;
    WaitOperation& operator=(const WaitOperation&) = delete;
    WaitOperation(WaitOperation&&) = delete;
    WaitOperation& operator=(WaitOperation&&) = delete;

    void begin(ExecutionRecord& waiter) noexcept { core_.begin(waiter); }

    void event_ready() noexcept { core_.event_ready(); }

    void commit_suspend() noexcept { core_.commit_suspend(); }

    /// Arm the cancellation subscription. Throws Cancelled first when the scope
    /// is already cancelled, leaving nothing armed.
    void subscribe_cancel(CancelScope& scope, void* context, CancelAction (*on_cancel)(void*) noexcept) {
        hook_ = on_cancel;
        subscription_context_ = context;
        scope.throw_if_cancelled();
        subscription_.arm(scope, this, &WaitOperation::notify_cancelled);
    }

    void begin_resume() noexcept {
        subscription_.disarm();
        core_.begin_resume();
    }

    void finish() noexcept {
        subscription_.disarm();
        core_.finish();
    }

    void rollback() noexcept {
        subscription_.disarm();
        core_.rollback();
    }

    [[nodiscard]] bool started() const noexcept { return core_.started(); }

    [[nodiscard]] bool resume_pending() const noexcept { return core_.resume_pending(); }

    [[nodiscard]] bool subscribed() const noexcept { return subscription_.armed(); }

private:
    static CancelAction notify_cancelled(void* context) noexcept {
        auto& self = *static_cast<WaitOperation*>(context);
        const CancelAction action =
            self.hook_ != nullptr ? self.hook_(self.subscription_context_) : CancelAction::RESUME;
        if (action == CancelAction::RESUME && !self.core_.resume_pending()) {
            self.core_.claim_resume();
        }
        return action;
    }

    WaitCore core_{};
    CancelSubscription subscription_{};
    void* subscription_context_ = nullptr;
    CancelAction (*hook_)(void*) noexcept = nullptr;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_WAIT_OPERATION_HPP
