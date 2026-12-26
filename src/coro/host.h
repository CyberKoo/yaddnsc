//
// Coroutine runtime — the opaque host extension surface.
//
// Narrow boundary for host code that bridges foreign threads into the runtime
// without exposing coro/detail/* or coro/loop.h:
//   - CancelObserver: allocation-free RAII cancellation hook on a CancelScope;
//   - NurseryToken:   loop-thread ingress token outliving its Nursery;
//   - LoopPoster:     cross-thread closure posting handle (Loop::post only).
//

#ifndef YADDNSC_CORO_HOST_H
#define YADDNSC_CORO_HOST_H

#include <cstddef>
#include <functional>
#include <memory>

namespace coro {

class CancelScope;
class Loop;
class Nursery;

namespace detail {
struct NurseryLifetime;
}  // namespace detail

/// Allocation-free RAII cancellation hook on a CancelScope (loop thread only).
///
/// The destructor disarms the hook, so a cancellation can no longer reach the
/// owner once the observer is gone.
class CancelObserver {
public:
    /// Arm `on_cancel` on `scope`.
    ///
    /// When the scope is cancelled, `on_cancel(owner)` is invoked once,
    /// synchronously with the cancellation, and the hook disarms itself. A
    /// scope that is already cancelled here fires the callback inline and
    /// leaves the observer disarmed. The callback must not throw, block,
    /// destroy scopes, or re-enter the runtime. `on_cancel` must not be null,
    /// and the observer must not remain armed beyond the lifetime of `scope`.
    CancelObserver(CancelScope& scope, void* owner, void (*on_cancel)(void*) noexcept) noexcept;
    ~CancelObserver() noexcept;

    CancelObserver(const CancelObserver&) = delete;
    CancelObserver& operator=(const CancelObserver&) = delete;
    CancelObserver(CancelObserver&&) = delete;
    CancelObserver& operator=(CancelObserver&&) = delete;

    /// Detach the hook; cancellation no longer reaches the callback.
    /// Idempotent.
    void disarm() noexcept;

    /// True while the hook is still subscribed to the scope.
    [[nodiscard]] bool armed() const noexcept;

private:
    struct Impl;

    [[nodiscard]] Impl* impl() noexcept;
    [[nodiscard]] const Impl* impl() const noexcept;

    // Sized and aligned for CancelObserver::Impl (verified by static_assert in host.cpp)
    // so construction never allocates and this header never includes coro/detail/*.
    alignas(void*) std::byte storage_[sizeof(void*) * 8]{};
};

/// Nursery ingress token for posted host callbacks, not an execution owner.
class NurseryToken {
public:
    NurseryToken() noexcept;
    ~NurseryToken() noexcept;
    NurseryToken(const NurseryToken&) noexcept;
    NurseryToken& operator=(const NurseryToken&) noexcept;
    NurseryToken(NurseryToken&&) noexcept;
    NurseryToken& operator=(NurseryToken&&) noexcept;

    /// Borrow the nursery while admission is open, otherwise null. Loop only.
    [[nodiscard]] Nursery* get() const noexcept;

    /// Whether captured from a nursery; use get() to check current admission.
    [[nodiscard]] explicit operator bool() const noexcept;

private:
    friend NurseryToken nursery_token(Nursery&) noexcept;

    explicit NurseryToken(std::shared_ptr<detail::NurseryLifetime> lifetime) noexcept;

    std::shared_ptr<detail::NurseryLifetime> lifetime_;
};

/// Capture the nursery's ingress token without allocating. Loop thread only.
[[nodiscard]] NurseryToken nursery_token(Nursery& nursery) noexcept;

/// Narrow cross-thread posting handle into a Loop.
///
/// Exposes only Loop::post() so host bridges never need coro/loop.h or mutable
/// access to loop lifecycle controls.
class LoopPoster {
public:
    LoopPoster() noexcept = default;

    [[nodiscard]] explicit operator bool() const noexcept { return loop_ != nullptr; }

    /// Post a callback onto the loop's cross-thread inbox. Thread-safe.
    void post(std::function<void()> fn) const;

private:
    friend LoopPoster loop_poster(Loop&) noexcept;

    explicit LoopPoster(Loop* loop) noexcept : loop_(loop) {}

    Loop* loop_ = nullptr;
};

/// Obtain a narrow posting handle for @p loop.
[[nodiscard]] LoopPoster loop_poster(Loop& loop) noexcept;

}  // namespace coro

#endif  // YADDNSC_CORO_HOST_H
