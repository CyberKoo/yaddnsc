#include "http.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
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
#include "coro/notification.hpp"
#include "coro/now.hpp"
#include "coro/nursery.hpp"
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
    enum class Phase { RUNNING, STOPPING, CANCELLED, FINISHING, DONE };

    State(std::shared_ptr<const http::Options> client_options, const std::chrono::milliseconds exchange_budget,
          http::ConnectionPool* pool)
        : options(std::move(client_options)), http_pool(pool), budget(exchange_budget) {}

    [[nodiscard]] AsyncOp* find_op(const std::uint64_t op_id) noexcept {
        for (const auto& op : ops) {
            if (op->id == op_id) {
                return op.get();
            }
        }
        return nullptr;
    }

    void record_error(const std::exception_ptr& err) noexcept {
        if (!error) {
            error = err;
        }
    }

    static void complete_http(State& state, const std::uint64_t op_id, AsyncHttpCompletion completion) noexcept {
        assert(state.active_tasks > 0);
        --state.active_tasks;
        std::erase_if(state.ops, [op_id](const auto& op) noexcept { return op->id == op_id; });
        try {
            state.completions.push_back(std::move(completion));
        } catch (...) {
            state.record_error(std::current_exception());
        }
        state.completion_changed.notify();
        if (state.active_tasks == 0) {
            state.drained.notify();
        }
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
            if (state->phase != Phase::RUNNING || op->cancel_slot.cancelled()) {
                guard.completion.packet =
                    make_error_event(op->id, YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0);
                co_return;
            }

            auto scoped = co_await op->cancel_slot.run(
                [&state,
                 &op](coro::CancelScope& scope) -> coro::Task<std::expected<http::Response, detail::DriverHttpError>> {
                    if (state->phase != Phase::RUNNING) {
                        scope.cancel();
                    }
                    scope.throw_if_cancelled();
                    const auto deadline = co_await coro::current_time() + state->budget;
                    co_return co_await detail::execute_driver_http(*state->options, state->http_pool, deadline, op->url,
                                                                   op->request);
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
        for (const auto& op : ops) {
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
            if (auto* op = state->find_op(op_id); op != nullptr) {
                op->cancel_slot.cancel();
            }
        }

        for (auto& start : commands.starts) {
            if (state->phase != Phase::RUNNING) {
                result.discarded.push_back(start.op_id);
                continue;
            }
            const bool explicitly_cancelled =
                std::ranges::find(commands.cancels, start.op_id) != commands.cancels.end();
            if (explicitly_cancelled) {
                result.discarded.push_back(start.op_id);
                state->completions.push_back(AsyncHttpCompletion{
                    start.op_id,
                    make_error_event(start.op_id, YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0),
                    {}});
                state->completion_changed.notify();
                continue;
            }

            if (state->group == nullptr) {
                throw std::logic_error("async HTTP pump is not bound to a nursery");
            }
            auto op = std::make_shared<AsyncOp>();
            const std::uint64_t op_id = start.op_id;
            op->id = op_id;
            op->url = std::move(start.url);
            op->request = std::move(start.request);
            state->ops.push_back(op);
            ++state->active_tasks;
            try {
                state->group->spawn_discard(run_http(state, std::move(op)));
            } catch (...) {
                --state->active_tasks;
                state->ops.pop_back();
                throw;
            }
        }
        commands.clear();
        result.idle = state->ops.empty() && state->completions.empty();
        return result;
    }

    std::shared_ptr<const http::Options> options;
    http::ConnectionPool* http_pool{nullptr};
    std::chrono::milliseconds budget;
    coro::Nursery* group{nullptr};
    std::deque<AsyncHttpCompletion> completions;
    std::vector<std::shared_ptr<AsyncOp>> ops;
    coro::Notification completion_changed;
    coro::Notification drained;
    std::size_t active_tasks{0};
    Phase phase{Phase::RUNNING};
    std::exception_ptr error;
};

AsyncHttpPump::NurseryBinding::NurseryBinding(AsyncHttpPump& pump, coro::Nursery& group) noexcept : pump_(&pump) {
    assert(pump_->state_->group == nullptr && "async HTTP pump is already bound to a nursery");
    pump_->state_->group = &group;
}

AsyncHttpPump::NurseryBinding::~NurseryBinding() noexcept {
    if (pump_ != nullptr && pump_->state_ != nullptr) {
        pump_->state_->group = nullptr;
    }
}

AsyncHttpPump::AsyncHttpPump(std::shared_ptr<const http::Options> options, const std::chrono::milliseconds budget,
                             http::ConnectionPool* http_pool)
    : state_(std::make_shared<State>(std::move(options), budget, http_pool)) {}

AsyncHttpPump::AsyncHttpPump(http::Options options, const std::chrono::milliseconds budget,
                             http::ConnectionPool* http_pool)
    : AsyncHttpPump(std::make_shared<const http::Options>(std::move(options)), budget, http_pool) {}

AsyncHttpPump::~AsyncHttpPump() = default;

AsyncHttpPump::NurseryBinding AsyncHttpPump::bind(coro::Nursery& group) noexcept {
    return NurseryBinding{*this, group};
}

AsyncHttpPump::ApplyResult AsyncHttpPump::apply(AsyncStepCommands commands, const bool terminal) {
    if (state_->error) {
        std::rethrow_exception(state_->error);
    }
    if (state_->phase == State::Phase::FINISHING || state_->phase == State::Phase::DONE) {
        throw std::logic_error("async HTTP pump has stopped");
    }
    return State::apply_now(state_, commands, terminal);
}

void AsyncHttpPump::cancel() noexcept {
    if (state_->phase == State::Phase::RUNNING || state_->phase == State::Phase::STOPPING) {
        state_->phase = State::Phase::CANCELLED;
    }
    state_->cancel_all();
    state_->completion_changed.notify();
}

coro::Task<void> AsyncHttpPump::finish() {
    if (state_->phase != State::Phase::DONE) {
        state_->phase = State::Phase::FINISHING;
        state_->cancel_all();
        while (state_->active_tasks > 0) {
            co_await state_->drained.wait();
        }
        state_->phase = State::Phase::DONE;
        state_->completion_changed.notify();
    }
    if (state_->error) {
        std::rethrow_exception(state_->error);
    }
}

coro::Task<std::optional<AsyncHttpCompletion>> AsyncHttpPump::next_completion() {
    while (state_->completions.empty() && !state_->error && state_->phase != State::Phase::CANCELLED &&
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
