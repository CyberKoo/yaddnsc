// Coroutine runtime — the offload admission node.
//
// One cancellable FIFO admission, owned by the awaiter's shared state and
// handed to the pool on admission via a function pointer and opaque owner
// context — no std::function wrapper or extra heap allocation.
//
// The completion contract below is the loop's whole view of an awaiter: an
// opaque context, a worker entry point, an optional lease-release hook for
// cancellation or failed submission, and one callback that reports a failed
// deferred submission. It names neither the awaitable nor its result cell, so
// loop.cpp never needs the offload awaitable's definition.
#ifndef YADDNSC_CORO_DETAIL_OFFLOAD_ADMISSION_H
#define YADDNSC_CORO_DETAIL_OFFLOAD_ADMISSION_H

#include <exception>

#include "coro/detail/intrusive_list.hpp"

namespace coro::detail {

struct OffloadAdmission {
    OffloadAdmission() noexcept { hook.bind(*this); }

    OffloadAdmission(const OffloadAdmission&) = delete;
    OffloadAdmission& operator=(const OffloadAdmission&) = delete;
    OffloadAdmission(OffloadAdmission&&) = delete;
    OffloadAdmission& operator=(OffloadAdmission&&) = delete;

    IntrusiveHook<OffloadAdmission> hook;
    /// Worker entry point, invoked on a pool thread with `owner`.
    void (*run)(void*) noexcept = nullptr;
    /// Optional hook to release the owner lease when cancelled before
    /// submission or when submission throws before the worker takes ownership.
    void (*release)(void*) noexcept = nullptr;
    /// Neutral completion contract: on a failed submission the loop calls this
    /// with `owner` and the exception, leaving the awaiter's own bookkeeping to
    /// it. Never null once the node carries a job.
    void (*failed)(void*, std::exception_ptr) noexcept = nullptr;
    void* owner = nullptr;
    bool submitted = false;

    [[nodiscard]] bool linked() const noexcept { return hook.linked(); }
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_OFFLOAD_ADMISSION_H
