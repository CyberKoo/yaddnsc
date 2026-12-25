//
// Coroutine runtime — the host extension surface (coro/host.h).
//
// The contracts the plugin host relies on: a CancelObserver fires exactly once
// on scope cancellation — inline during construction when the scope is already
// cancelled — and a NurseryToken outlives its group without dangling.
//

#include "coro/host.h"

#include <coroutine>
#include <string>

#include <gtest/gtest.h>

#include "coro/coro.h"
#include "coro/detail/access.h"

namespace {

TEST(HostSurface, ObserverFiresOnCancel) {
    coro::CancelScope scope{coro::detail::ScopeAccess::construct_key()};
    int fired = 0;
    {
        const coro::CancelObserver observer{scope, &fired, [](void* owner) noexcept { ++*static_cast<int*>(owner); }};
        EXPECT_TRUE(observer.armed());
        EXPECT_EQ(fired, 0);
        scope.cancel();
        EXPECT_EQ(fired, 1);
        EXPECT_FALSE(observer.armed());
    }
    // Destruction after cancellation must not touch the scope again.
}

TEST(HostSurface, ObserverOnCancelledScopeFiresDuringConstruction) {
    coro::CancelScope scope{coro::detail::ScopeAccess::construct_key()};
    scope.cancel();
    int fired = 0;
    const coro::CancelObserver observer{scope, &fired, [](void* owner) noexcept { ++*static_cast<int*>(owner); }};
    EXPECT_EQ(fired, 1);
    EXPECT_FALSE(observer.armed());
}

TEST(HostSurface, ObserverFiresOnceAcrossRepeatedCancels) {
    coro::CancelScope scope{coro::detail::ScopeAccess::construct_key()};
    int fired = 0;
    const coro::CancelObserver observer{scope, &fired, [](void* owner) noexcept { ++*static_cast<int*>(owner); }};
    scope.cancel();
    scope.cancel();
    EXPECT_EQ(fired, 1);
}

TEST(HostSurface, DisarmedObserverIsNotNotified) {
    coro::CancelScope scope{coro::detail::ScopeAccess::construct_key()};
    int fired = 0;
    coro::CancelObserver observer{scope, &fired, [](void* owner) noexcept { ++*static_cast<int*>(owner); }};
    observer.disarm();
    EXPECT_FALSE(observer.armed());
    scope.cancel();
    EXPECT_EQ(fired, 0);
}

TEST(HostSurface, DestroyedObserverIsNotNotified) {
    coro::CancelScope scope{coro::detail::ScopeAccess::construct_key()};
    int fired = 0;
    {
        const coro::CancelObserver observer{scope, &fired, [](void* owner) noexcept { ++*static_cast<int*>(owner); }};
    }
    scope.cancel();
    EXPECT_EQ(fired, 0);
}

TEST(HostSurface, NurseryTokenOutlivesItsGroup) {
    coro::ManualClock clock;
    coro::Loop loop{clock};
    coro::NurseryToken token{};
    EXPECT_FALSE(token);
    EXPECT_EQ(token.get(), nullptr);
    bool inside_ok = false;

    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery(
            [&](coro::Nursery& group) -> coro::Task<void> {
                token = coro::nursery_token(group);
                inside_ok = token.get() == &group;
                co_return;
            },
            coro::NurseryPolicy::SUPERVISOR);
    }());

    EXPECT_TRUE(inside_ok);
    EXPECT_EQ(token.get(), nullptr);
}

}  // namespace
