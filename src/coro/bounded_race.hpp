//
// Coroutine runtime — bounded concurrent race combinator.
//

#ifndef YADDNSC_CORO_BOUNDED_RACE_HPP
#define YADDNSC_CORO_BOUNDED_RACE_HPP

#include <algorithm>
#include <cstddef>
#include <utility>

#include <concepts>

#include "coro/cancel_scope.h"
#include "coro/nursery.hpp"
#include "coro/scope.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"

namespace coro {

/// Run up to `max_concurrent` tasks concurrently over `[0, total)`.
///
/// Each slot is filled by invoking `launch(index)` (which must return
/// `Task<Result>`). Whenever a child finishes (in completion order),
/// `on_complete(Result)` is invoked:
///   - returning `true` ends the race immediately, cancelling and joining all
///     remaining in-flight siblings;
///   - returning `false` refills the freed slot with the next pending index.
///
/// Ancestor cancellation propagates normally; child defects follow strict
/// nursery semantics.
template<typename Result, typename LaunchFn, typename OnCompleteFn>
    requires std::invocable<LaunchFn&, std::size_t> &&
             std::convertible_to<std::invoke_result_t<OnCompleteFn&, Result>, bool>
[[nodiscard]] Task<void> run_bounded_race(const std::size_t total, const std::size_t max_concurrent, LaunchFn launch,
                                          OnCompleteFn on_complete) {
    if (total == 0 || max_concurrent == 0) {
        co_return;
    }

    const std::size_t limit = std::min(total, max_concurrent);
    co_await with_cancel_scope([total, limit, launch = std::move(launch),
                                on_complete = std::move(on_complete)](CancelScope& race) mutable -> Task<void> {
        co_await with_nursery([&](Nursery& group) -> Task<void> {
            std::size_t next_index = 0;
            const auto spawn_next = [&] {
                if (next_index < total) {
                    group.spawn(launch(next_index));
                    ++next_index;
                }
            };
            for (std::size_t i = 0; i < limit; ++i) {
                spawn_next();
            }
            while (auto completed = co_await group.next<Result>()) {
                if (on_complete(std::move(completed->value()))) {
                    race.cancel();
                    break;
                }
                spawn_next();
            }
        });
    });
}

}  // namespace coro

#endif  // YADDNSC_CORO_BOUNDED_RACE_HPP
