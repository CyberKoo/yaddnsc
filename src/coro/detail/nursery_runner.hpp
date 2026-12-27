// Coroutine runtime — runner-owned nursery resources and its single close path.
#ifndef YADDNSC_CORO_DETAIL_NURSERY_RUNNER_HPP
#define YADDNSC_CORO_DETAIL_NURSERY_RUNNER_HPP

#include <exception>
#include <functional>
#include <optional>
#include <utility>
#include <vector>  // IWYU pragma: keep — state.unobserved_errors() returns std::vector

#include "coro/detail/access.h"
#include "coro/detail/context_awaitables.hpp"
#include "coro/detail/nursery_state.hpp"
#include "coro/group_error.h"
#include "coro/nursery.hpp"
#include "coro/task.hpp"

namespace coro::detail {

/// Inputs are owned by value at their final addresses before invoking Fn&.
/// Optional storage permits explicit Fn -> Resources -> state release on every
/// exit, including an allocation failure during post-drain error aggregation.
template<typename Resources, typename Fn>
Task<void> run_nursery(std::optional<Resources> resources, std::optional<Fn> fn, NurseryPolicy policy) {
    auto& execution = co_await CurrentRecord{};
    std::optional<NurseryState> storage;

    struct Cleanup {
        std::optional<Resources>& resources;
        std::optional<Fn>& fn;
        std::optional<NurseryState>& state;

        Cleanup(std::optional<Resources>& res, std::optional<Fn>& body_fn, std::optional<NurseryState>& st) noexcept
            : resources(res), fn(body_fn), state(st) {}

        Cleanup(const Cleanup&) = delete;
        Cleanup& operator=(const Cleanup&) = delete;
        Cleanup(Cleanup&&) = delete;
        Cleanup& operator=(Cleanup&&) = delete;

        ~Cleanup() noexcept {
            if (state) {
                state->clear_results();
            }
            fn.reset();
            resources.reset();
            state.reset();
        }
    } cleanup{resources, fn, storage};

    auto& state = storage.emplace(execution.loop(), execution.scope(), execution, policy);
    Nursery nursery{&state};

    std::exception_ptr body_error;
    bool body_cancelled = false;
    try {
        Task<void> body = std::invoke(*fn, nursery, *resources);
        co_await TaskAccess::await_in_scope(body, *execution.loop(), state.scope());
    } catch (const Cancelled&) {
        body_error = std::current_exception();
        body_cancelled = true;
    } catch (...) {
        body_error = std::current_exception();
    }

    state.close();
    if (body_error) {
        state.on_body_failed(body_error, body_cancelled);
    }
    co_await AllDoneAwaitable{&state};

    if (!state.is_supervisor()) {
        if (const auto& first = state.first_error()) {
            std::rethrow_exception(first);
        }
    } else {
        auto unobserved = state.unobserved_errors();
        if (!unobserved.empty()) {
            if (body_error && !body_cancelled) {
                unobserved.push_back(std::move(body_error));
            }
            throw GroupError{std::move(unobserved)};
        }
    }
    // Nursery exit absorbs its own cancel() and propagates defects or ancestor cancellation.
    [[maybe_unused]] const bool absorbed = finalize_scope_exit(state.scope(), body_error);
}

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_NURSERY_RUNNER_HPP
