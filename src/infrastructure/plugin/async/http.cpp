#include "http.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <yaddnsc/sdk/driver_abi.h>

#include "coro/cancel_scope.h"
#include "coro/cancel_slot.hpp"
#include "coro/cancelled.h"
#include "coro/checkpoint.hpp"
#include "coro/notification.hpp"
#include "coro/now.hpp"
#include "coro/nursery.hpp"
#include "coro/with_nursery.hpp"
#include "infrastructure/http/types.h"
#include "infrastructure/plugin/async/event_packet.h"
#include "infrastructure/plugin/detail/driver_http.h"

namespace plugin {
namespace {

struct AsyncOp {
    std::uint64_t id{0};
    std::string url;
    http::Request request;
    coro::CancelSlot cancel_slot;
};

}  // namespace

struct AsyncHttpPump::State {
    enum class Phase { RUNNING, STOPPING, FINISHING, DONE };

    State(std::shared_ptr<const http::Options> client_options, const std::chrono::milliseconds exchange_budget)
        : options(std::move(client_options)), budget(exchange_budget) {}

    [[nodiscard]] bool is_stopping() const noexcept { return phase != Phase::RUNNING; }

    void record_error(std::exception_ptr err) noexcept {
        if (!error) {
            error = std::move(err);
        }
    }

    static void complete_http(State& state, const std::uint64_t op_id, AsyncHttpCompletion completion) noexcept {
        assert(state.active_tasks > 0);
        --state.active_tasks;
        state.ops.erase(op_id);
        try {
            state.completions.push_back(std::move(completion));
        } catch (...) {
            state.record_error(std::current_exception());
        }
        state.completion_changed.notify();
        state.changed.notify();
    }

    struct CompletionGuard {
        State& state;
        std::uint64_t op_id;
        AsyncHttpCompletion completion{};

        CompletionGuard(State& s, const std::uint64_t id) noexcept : state(s), op_id(id) {}

        CompletionGuard(const CompletionGuard&) = delete;
        CompletionGuard& operator=(const CompletionGuard&) = delete;
        CompletionGuard(CompletionGuard&&) = delete;
        CompletionGuard& operator=(CompletionGuard&&) = delete;

        ~CompletionGuard() noexcept { complete_http(state, op_id, std::move(completion)); }
    };

    static coro::Task<void> run_http(std::shared_ptr<State> state, std::shared_ptr<AsyncOp> op) {
        CompletionGuard guard{*state, op->id};
        guard.completion.op_id = op->id;
        try {
            if (state->is_stopping() || op->cancel_slot.cancelled() || state->cancel_requested) {
                guard.completion.packet =
                    make_error_event(op->id, YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0);
                co_return;
            }

            auto scoped = co_await op->cancel_slot.run(
                [&state,
                 &op](coro::CancelScope& scope) -> coro::Task<std::expected<http::Response, detail::DriverHttpError>> {
                    if (state->is_stopping() || state->cancel_requested) {
                        scope.cancel();
                    }
                    scope.throw_if_cancelled();
                    const auto deadline = co_await coro::current_time() + state->budget;
                    co_return co_await detail::execute_driver_http(*state->options, deadline, op->url, op->request);
                });

            if (scoped.cancelled) {
                guard.completion.packet =
                    make_error_event(op->id, YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0);
            } else {
                assert(!scoped.timed_out);
                assert(scoped.has_value());
                if (*scoped) {
                    guard.completion.packet = make_http_event(op->id, std::move(**scoped));
                } else {
                    auto& err = (*scoped).error();
                    guard.completion.packet =
                        make_error_event(op->id, err.status, std::move(err.message), err.retry_after_seconds);
                }
            }
        } catch (const coro::Cancelled&) {
            guard.completion.packet =
                make_error_event(op->id, YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0);
        } catch (...) {
            guard.completion.defect = std::current_exception();
        }
    }

    void cancel_all() noexcept {
        for (auto& [id, op] : ops) {
            op->cancel_slot.cancel();
        }
    }

    static ApplyResult apply_now(const std::shared_ptr<State>& state, AsyncStepCommands& commands,
                                 const bool terminal) {
        ApplyResult result;
        if (terminal) {
            if (state->phase == Phase::RUNNING) {
                state->phase = Phase::STOPPING;
            }
            state->cancel_all();
            result.discarded.reserve(commands.starts.size());
            for (const auto& start : commands.starts) {
                result.discarded.push_back(start.op_id);
            }
            commands.clear();
            result.idle = state->ops.empty() && state->completions.empty();
            return result;
        }

        for (const std::uint64_t op_id : commands.cancels) {
            if (const auto it = state->ops.find(op_id); it != state->ops.end()) {
                it->second->cancel_slot.cancel();
            }
        }

        for (auto& start : commands.starts) {
            if (state->is_stopping() || state->cancel_requested) {
                result.discarded.push_back(start.op_id);
                continue;
            }
            const bool explicitly_cancelled =
                std::find(commands.cancels.begin(), commands.cancels.end(), start.op_id) != commands.cancels.end();
            if (explicitly_cancelled) {
                result.discarded.push_back(start.op_id);
                state->completions.push_back(AsyncHttpCompletion{
                    start.op_id,
                    make_error_event(start.op_id, YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0),
                    {}});
                state->completion_changed.notify();
                continue;
            }

            assert(state->group != nullptr);
            auto op = std::make_shared<AsyncOp>();
            const std::uint64_t op_id = start.op_id;
            op->id = op_id;
            op->url = std::move(start.url);
            op->request = std::move(start.request);
            state->ops.emplace(op_id, op);
            ++state->active_tasks;
            try {
                state->group->spawn_discard(run_http(state, std::move(op)));
            } catch (...) {
                --state->active_tasks;
                state->ops.erase(op_id);
                throw;
            }
        }
        commands.clear();
        result.idle = state->ops.empty() && state->completions.empty();
        return result;
    }

    static coro::Task<void> pump_main(std::shared_ptr<State> state) {
        try {
            co_await coro::with_nursery(
                [&state](coro::Nursery& group) -> coro::Task<void> {
                    struct GroupBind {
                        State& state;

                        GroupBind(State& s, coro::Nursery& g) noexcept : state(s) {
                            state.group = &g;
                            state.started.notify();
                        }

                        GroupBind(const GroupBind&) = delete;
                        GroupBind& operator=(const GroupBind&) = delete;
                        GroupBind(GroupBind&&) = delete;
                        GroupBind& operator=(GroupBind&&) = delete;

                        ~GroupBind() noexcept { state.group = nullptr; }
                    } bind{*state, group};

                    for (;;) {
                        if (state->cancel_requested || state->is_stopping()) {
                            state->cancel_all();
                        }
                        if (state->phase == Phase::FINISHING && state->active_tasks == 0 &&
                            state->active_applies == 0) {
                            co_return;
                        }
                        co_await state->changed.wait();
                    }
                },
                coro::NurseryPolicy::SUPERVISOR);
        } catch (...) {
            state->record_error(std::current_exception());
        }

        state->phase = Phase::DONE;
        state->started.notify();
        state->changed.notify();
        state->completion_changed.notify();
        state->finished.notify();
    }

    std::shared_ptr<const http::Options> options;
    std::chrono::milliseconds budget;
    coro::Nursery* group{nullptr};
    std::deque<AsyncHttpCompletion> completions;
    std::map<std::uint64_t, std::shared_ptr<AsyncOp>> ops;
    coro::Notification started;
    coro::Notification changed;
    coro::Notification completion_changed;
    coro::Notification finished;
    std::size_t active_tasks{0};
    std::size_t active_applies{0};
    Phase phase{Phase::RUNNING};
    bool cancel_requested{false};
    std::exception_ptr error;
};

AsyncHttpPump::AsyncHttpPump(std::shared_ptr<const http::Options> options, const std::chrono::milliseconds budget)
    : state_(std::make_shared<State>(std::move(options), budget)) {}

AsyncHttpPump::AsyncHttpPump(http::Options options, const std::chrono::milliseconds budget)
    : AsyncHttpPump(std::make_shared<const http::Options>(std::move(options)), budget) {}

AsyncHttpPump::~AsyncHttpPump() = default;

coro::Task<void> AsyncHttpPump::run() {
    co_await State::pump_main(state_);
}

coro::Task<AsyncHttpPump::ApplyResult> AsyncHttpPump::apply(AsyncStepCommands commands, const bool terminal) {
    if (state_->error) {
        std::rethrow_exception(state_->error);
    }
    if (state_->phase == State::Phase::FINISHING || state_->phase == State::Phase::DONE) {
        throw std::logic_error("async HTTP pump has stopped");
    }

    struct ActiveApplyGuard {
        State& state;

        explicit ActiveApplyGuard(State& s) noexcept : state(s) { ++state.active_applies; }

        ActiveApplyGuard(const ActiveApplyGuard&) = delete;
        ActiveApplyGuard& operator=(const ActiveApplyGuard&) = delete;
        ActiveApplyGuard(ActiveApplyGuard&&) = delete;
        ActiveApplyGuard& operator=(ActiveApplyGuard&&) = delete;

        ~ActiveApplyGuard() noexcept {
            --state.active_applies;
            state.changed.notify();
        }
    } guard{*state_};

    if (state_->group == nullptr) {
        while (state_->group == nullptr && state_->phase != State::Phase::DONE) {
            co_await state_->started.wait();
        }
    } else {
        co_await coro::checkpoint();
    }

    if (state_->error) {
        std::rethrow_exception(state_->error);
    }
    if (state_->phase == State::Phase::DONE) {
        throw std::logic_error("async HTTP pump stopped before applying commands");
    }
    co_return State::apply_now(state_, commands, terminal);
}

void AsyncHttpPump::cancel() noexcept {
    state_->cancel_requested = true;
    state_->cancel_all();
    state_->changed.notify();
    state_->completion_changed.notify();
}

coro::Task<void> AsyncHttpPump::finish() {
    if (state_->phase == State::Phase::RUNNING || state_->phase == State::Phase::STOPPING) {
        state_->phase = State::Phase::FINISHING;
        state_->cancel_all();
        state_->changed.notify();
    }
    if (state_->phase != State::Phase::DONE) {
        co_await state_->finished.wait();
    }
    if (state_->error) {
        std::rethrow_exception(state_->error);
    }
}

coro::Task<std::optional<AsyncHttpCompletion>> AsyncHttpPump::next_completion() {
    while (state_->completions.empty() && !state_->error && !state_->cancel_requested &&
           state_->phase != State::Phase::DONE) {
        co_await state_->completion_changed.wait();
    }
    if (state_->error) {
        std::rethrow_exception(state_->error);
    }
    if (!state_->completions.empty()) {
        auto completion = std::move(state_->completions.front());
        state_->completions.pop_front();
        co_return completion;
    }
    co_return std::nullopt;
}

}  // namespace plugin
