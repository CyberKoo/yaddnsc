//
// Coroutine runtime — opaque host extension surface implementation.
//

#include "host.h"

#include <cassert>
#include <functional>
#include <memory>
#include <new>
#include <utility>

#include "coro/cancel_scope.h"
#include "coro/detail/nursery_state.hpp"
#include "coro/detail/wait_operation.hpp"
#include "coro/loop.h"
#include "coro/nursery.hpp"

namespace coro {

struct CancelObserver::Impl {
    Impl(CancelScope& scope, void* owner_ptr, void (*callback)(void*) noexcept) noexcept
        : on_cancel(callback), owner(owner_ptr) {
        assert(on_cancel != nullptr && "arming a callbackless CancelObserver");
        subscription.arm(scope, this, &Impl::dispatch);
    }

    ~Impl() noexcept { subscription.disarm(); }

    static detail::CancelAction dispatch(void* context) noexcept {
        auto& self = *static_cast<Impl*>(context);
        self.on_cancel(self.owner);
        return detail::CancelAction::WAIT_EXTERNAL;
    }

    detail::CancelSubscription subscription{};
    void (*on_cancel)(void*) noexcept = nullptr;
    void* owner = nullptr;
};

CancelObserver::Impl* CancelObserver::impl() noexcept {
    static_assert(sizeof(Impl) <= sizeof(storage_));
    static_assert(alignof(Impl) <= alignof(void*));
    return std::launder(reinterpret_cast<Impl*>(storage_));
}

const CancelObserver::Impl* CancelObserver::impl() const noexcept {
    return std::launder(reinterpret_cast<const Impl*>(storage_));
}

CancelObserver::CancelObserver(CancelScope& scope, void* owner, void (*on_cancel)(void*) noexcept) noexcept {
    std::construct_at(reinterpret_cast<Impl*>(storage_), scope, owner, on_cancel);
}

CancelObserver::~CancelObserver() noexcept {
    std::destroy_at(impl());
}

void CancelObserver::disarm() noexcept {
    impl()->subscription.disarm();
}

bool CancelObserver::armed() const noexcept {
    return impl()->subscription.armed();
}

NurseryToken::NurseryToken() noexcept = default;
NurseryToken::~NurseryToken() noexcept = default;
NurseryToken::NurseryToken(const NurseryToken&) noexcept = default;
NurseryToken& NurseryToken::operator=(const NurseryToken&) noexcept = default;
NurseryToken::NurseryToken(NurseryToken&&) noexcept = default;
NurseryToken& NurseryToken::operator=(NurseryToken&&) noexcept = default;

NurseryToken::NurseryToken(std::shared_ptr<detail::NurseryLifetime> lifetime) noexcept
    : lifetime_(std::move(lifetime)) {}

Nursery* NurseryToken::get() const noexcept {
    return lifetime_ != nullptr ? lifetime_->nursery : nullptr;
}

NurseryToken::operator bool() const noexcept {
    return lifetime_ != nullptr;
}

NurseryToken nursery_token(Nursery& nursery) noexcept {
    return NurseryToken(detail::NurseryAccess::lifetime(nursery));
}

void LoopPoster::post(std::function<void()> fn) const {
    assert(loop_ != nullptr && "posting through an empty LoopPoster");
    loop_->post(std::move(fn));
}

LoopPoster loop_poster(Loop& loop) noexcept {
    return LoopPoster{&loop};
}

}  // namespace coro
