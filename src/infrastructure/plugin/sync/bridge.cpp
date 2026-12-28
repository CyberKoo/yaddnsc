//
// plugin — the worker ↔ loop bridge for host-service HTTP (implementation).
//

#include "bridge.h"

#include <chrono>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include <spdlog/spdlog.h>
#include <yaddnsc/sdk/driver_abi.h>

#include "coro/cancel_scope.h"
#include "coro/cancelled.h"
#include "coro/host.h"
#include "coro/now.hpp"
#include "coro/nursery.hpp"
#include "coro/scope.hpp"
#include "infrastructure/plugin/detail/driver_http.h"

namespace plugin {

BridgeCall::BridgeCall(std::string url, http::Request request, std::shared_ptr<BridgeSession> session)
    : session_(std::move(session)), url_(std::move(url)), request_(std::move(request)) {}

namespace {

/// Fulfils a bridge promise exactly once, on every path.
///
/// Ownership: holds a share of the call. The destructor runs when the
/// loop-side coroutine completes *or* is reaped by its group, so the worker is
/// released even when the coroutine never reached its normal end.
struct PromiseFulfil {
    std::shared_ptr<BridgeCall> call;
    BridgeSession* session;  // Borrowed from call->session_, which outlives call.
    std::promise<std::expected<http::Response, BridgeError>>* promise;
    bool done = false;

    PromiseFulfil(std::shared_ptr<BridgeCall> bridge_call, BridgeSession* bridge_session,
                  std::promise<std::expected<http::Response, BridgeError>>* bridge_promise) noexcept
        : call(std::move(bridge_call)), session(bridge_session), promise(bridge_promise) {}

    PromiseFulfil(const PromiseFulfil&) = delete;
    PromiseFulfil& operator=(const PromiseFulfil&) = delete;
    PromiseFulfil(PromiseFulfil&&) = delete;
    PromiseFulfil& operator=(PromiseFulfil&&) = delete;

    void set(std::expected<http::Response, BridgeError> value) {
        if (!done) {
            promise->set_value(std::move(value));
            done = true;
        }
    }

    ~PromiseFulfil() noexcept {
        if (session != nullptr) {
            session->unregister_call(call);
        }
        if (!done) {
            done = true;
            try {
                promise->set_value(std::unexpected(BridgeError{YADDNSC_STATUS_CANCELLED, {}}));
            } catch (...) {
                // set_value allocates for the message; a failure here cannot be
                // reported anywhere, and must not terminate.
            }
        }
    }
};

void cancel_with_poster(const coro::LoopPoster poster, std::shared_ptr<BridgeCall> call) noexcept {
    if (call == nullptr) {
        return;
    }
    // Latch the flag at once (any thread): a serve_exchange that has not
    // started yet sees it and never starts the exchange.
    call->mark_cancelled();
    try {
        // The scope itself is loop-thread state, so the cancel is delivered
        // through the inbox; a call whose exchange already finished reads as
        // null and is skipped.
        poster.post([call = std::move(call)] { call->cancel_on_loop(); });
    } catch (...) {
        // The post allocates; without it the in-flight exchange finishes on its
        // own wait budget, which is the pre-cancel behaviour for this one call.
    }
}

}  // namespace

namespace detail {

coro::Task<void> serve_exchange(std::shared_ptr<const BridgeState> state, std::shared_ptr<BridgeCall> call) {
    auto* const session = call->session_.get();
    auto* const promise = &call->promise_;
    PromiseFulfil fulfil{std::move(call), session, promise};
    std::expected<http::Response, BridgeError> result{
        std::unexpect, BridgeError{YADDNSC_STATUS_CANCELLED, "the request was cancelled"}};
    try {
        // A cancel() that landed before this coroutine started (its posted
        // scope lookup found nothing to cancel) is honoured here instead of
        // starting a doomed exchange. Set from a fresh error rather than
        // moving `result`: GCC 15 at -O3 mis-reads the moved expected's union
        // storage in this coroutine frame as maybe-uninitialized.
        if (fulfil.call->is_cancelled() || (fulfil.call->session_ && fulfil.call->session_->cancelled())) {
            fulfil.set(std::unexpected(BridgeError{YADDNSC_STATUS_CANCELLED, "the request was cancelled"}));
            co_return;
        }
        (co_await coro::current_scope()).throw_if_cancelled();
        // Only durations cross clock domains. Sample loop time first so the
        // translation cannot extend the worker's real-time budget.
        const auto loop_now = co_await coro::current_time();
        const auto steady_now = state->steady_now();
        if (fulfil.call->worker_deadline_ <= steady_now) {
            fulfil.set(
                std::unexpected(BridgeError{YADDNSC_STATUS_NETWORK_ERROR, "the API server did not respond in time"}));
            co_return;
        }
        const auto remaining = fulfil.call->worker_deadline_ - steady_now;
        const auto loop_deadline = loop_now + remaining;
        // The exchange runs in the call's own cancel scope, bound through
        // cancel_slot_: a workflow abandon (Bridge::cancel) cancels the
        // in-flight exchange itself, not just the worker's wait on it.
        auto scoped = co_await fulfil.call->cancel_slot_.run(
            [&state, &fulfil, loop_deadline](
                coro::CancelScope& call_scope) -> coro::Task<std::expected<http::Response, DriverHttpError>> {
                if (fulfil.call->session_ && fulfil.call->session_->cancelled()) {
                    call_scope.cancel();
                }
                call_scope.throw_if_cancelled();
                co_return co_await execute_driver_http(*state->options, state->http_pool, loop_deadline,
                                                       fulfil.call->url_, fulfil.call->request_);
            });
        if (scoped.cancelled) {
            fulfil.call->mark_cancelled();
            result = std::unexpected(BridgeError{YADDNSC_STATUS_CANCELLED, "the request was cancelled"});
        } else if (*scoped) {
            result = std::move(**scoped);
        } else {
            auto& error = (*scoped).error();
            if (error.status == YADDNSC_STATUS_CANCELLED) {
                fulfil.call->mark_cancelled();
            }
            result = std::unexpected(BridgeError{error.status, std::move(error.message), error.retry_after_seconds});
        }
    } catch (const coro::Cancelled&) {
        fulfil.call->mark_cancelled();
        result = std::unexpected(BridgeError{YADDNSC_STATUS_CANCELLED, "the request was cancelled"});
    } catch (...) {
        // Preserve host defects for the owning session's result/root error boundary.
        result = std::unexpected(BridgeError{
            YADDNSC_STATUS_INTERNAL_ERROR, "the request failed due to an internal error", 0, std::current_exception()});
    }
    fulfil.set(std::move(result));
    co_return;
}

}  // namespace detail

Bridge::Bridge(coro::LoopPoster poster, std::shared_ptr<const http::Options> options,
               std::chrono::milliseconds wait_budget, http::ConnectionPool* http_pool)
    : poster_(poster),
      state_(std::make_shared<const detail::BridgeState>(
          detail::BridgeState{.options = std::move(options), .wait_budget = wait_budget, .http_pool = http_pool})) {}

Bridge::Bridge(coro::LoopPoster poster, http::Options options, std::chrono::milliseconds wait_budget,
               http::ConnectionPool* http_pool)
    : Bridge(poster, std::make_shared<const http::Options>(std::move(options)), wait_budget, http_pool) {}

Bridge::~Bridge() = default;

// A worker retains its own lease independently of the caller and posted children.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
std::expected<http::Response, BridgeError> Bridge::exchange(std::shared_ptr<BridgeCall> call) {
    if (call == nullptr || call->session_ == nullptr) {
        return std::unexpected(
            BridgeError{YADDNSC_STATUS_INVALID_ARGUMENT, "bridge exchange requires a call with an active session"});
    }
    // Read every member before the post: from here on the exchange touches only
    // its own locals and the shared state, so the Bridge may be destroyed while
    // the worker is still blocked on an abandoned call.
    const coro::LoopPoster poster = poster_;
    auto state = state_;
    auto future = call->promise_.get_future();
    call->worker_deadline_ = std::chrono::steady_clock::now() + state->wait_budget;

    try {
        // spawn_discard: the session nursery owns every exchange child through
        // retirement; discarding the handle avoids accumulating retired frames.
        poster.post([state = std::move(state), call] {
            // Admission happens on the loop, where scope closure and posting
            // cannot race. The shared token survives the group it refers to.
            const auto owner = call->session_->admission_token();
            auto* group = owner.get();
            if (group == nullptr || group->scope().cancelled() || call->is_cancelled() || call->session_->cancelled()) {
                call->mark_cancelled();
                call->promise_.set_value(std::unexpected(BridgeError{YADDNSC_STATUS_CANCELLED, {}}));
                return;
            }
            try {
                call->session_->register_call(call);
                group->spawn_discard(detail::serve_exchange(state, call));
            } catch (...) {
                call->session_->unregister_call(call);
                // Starting a child may allocate; dispatch failure is a request
                // failure, not an exception escaping the loop callback.
                call->promise_.set_value(
                    std::unexpected(BridgeError{YADDNSC_STATUS_INTERNAL_ERROR, {}, 0, std::current_exception()}));
            }
        });
    } catch (...) {
        auto defect = std::current_exception();
        std::string message;
        try {
            message = "the request could not be dispatched";
        } catch (...) {
        }
        return std::unexpected(BridgeError{YADDNSC_STATUS_INTERNAL_ERROR, std::move(message), 0, defect});
    }

    if (future.wait_until(call->worker_deadline_) != std::future_status::ready) {
        cancel_with_poster(poster, std::move(call));
        return std::unexpected(BridgeError{YADDNSC_STATUS_NETWORK_ERROR, "the API server did not respond in time"});
    }
    return future.get();
}

void Bridge::cancel(std::shared_ptr<BridgeCall> call) noexcept {
    cancel_with_poster(poster_, std::move(call));
}

}  // namespace plugin
