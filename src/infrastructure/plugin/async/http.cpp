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
#include "coro/cancelled.h"
#include "coro/notification.hpp"
#include "coro/now.hpp"
#include "coro/nursery.hpp"
#include "coro/scope.hpp"
#include "coro/with_nursery.hpp"
#include "infrastructure/http/types.h"
#include "infrastructure/plugin/async/event_packet.h"
#include "infrastructure/plugin/detail/driver_http.h"

namespace plugin {
namespace {

enum class OpState { PENDING, RUNNING, FINISHING, CANCEL_PENDING, COMPLETED };

struct AsyncOp {
    std::uint64_t id{0};
    std::string url;
    http::Request request;
    coro::CancelScope* scope{nullptr};
    OpState state{OpState::PENDING};
};

void cancel_op(AsyncOp& op) noexcept {
    switch (op.state) {
        case OpState::PENDING:
            op.state = OpState::CANCEL_PENDING;
            break;
        case OpState::RUNNING:
            assert(op.scope != nullptr);
            op.scope->cancel();
            break;
        case OpState::FINISHING:
        case OpState::CANCEL_PENDING:
        case OpState::COMPLETED:
            break;
    }
}

struct ApplyWait {
    coro::Notification done;
    AsyncHttpPump::ApplyResult result;
    std::exception_ptr error;
};

struct Command {
    AsyncStepCommands commands{};
    bool terminal{false};
    std::shared_ptr<ApplyWait> wait{};
};

}  // namespace

struct AsyncHttpPump::State {
    enum class Phase { RUNNING, STOPPING, FINISHING, DONE };

    State(http::Options client_options, const std::chrono::milliseconds exchange_budget)
        : options(std::move(client_options)), budget(exchange_budget) {}

    [[nodiscard]] bool is_stopping() const noexcept { return phase != Phase::RUNNING; }

    void record_error(std::exception_ptr err) noexcept {
        if (!error) {
            error = std::move(err);
        }
    }

    static void complete_http(std::shared_ptr<State> state, const std::shared_ptr<AsyncOp>& op,
                              AsyncHttpCompletion completion) noexcept {
        assert(op->state != OpState::COMPLETED);
        assert(state->active_tasks > 0);
        op->state = OpState::COMPLETED;
        --state->active_tasks;
        state->ops.erase(op->id);
        try {
            state->completions.push_back(std::move(completion));
        } catch (...) {
            state->record_error(std::current_exception());
        }
        state->completion_changed.notify();
        state->changed.notify();
    }

    struct CompletionGuard {
        std::shared_ptr<State> state;
        std::shared_ptr<AsyncOp> op;
        AsyncHttpCompletion completion{};

        ~CompletionGuard() noexcept { complete_http(std::move(state), op, std::move(completion)); }
    };

    static coro::Task<void> run_http(std::shared_ptr<State> state, std::shared_ptr<AsyncOp> op) {
        CompletionGuard guard{state, op};
        guard.completion.op_id = op->id;
        try {
            if (state->is_stopping() || op->state == OpState::CANCEL_PENDING || state->cancel_requested) {
                guard.completion.packet =
                    make_error_event(op->id, YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0);
                co_return;
            }

            auto scoped = co_await coro::with_cancel_scope(
                [&state,
                 &op](coro::CancelScope& scope) -> coro::Task<std::expected<http::Response, detail::DriverHttpError>> {
                    const bool already_cancelled =
                        state->is_stopping() || op->state == OpState::CANCEL_PENDING || state->cancel_requested;
                    op->scope = &scope;
                    op->state = OpState::RUNNING;
                    struct ScopeBorrow {
                        AsyncOp& op;
                        ~ScopeBorrow() noexcept {
                            op.scope = nullptr;
                            op.state = OpState::FINISHING;
                        }
                    } borrow{*op};
                    if (already_cancelled) {
                        scope.cancel();
                    }
                    scope.throw_if_cancelled();
                    const auto deadline = co_await coro::current_time() + state->budget;
                    co_return co_await detail::execute_driver_http(state->options, deadline, op->url, op->request);
                });

            if (scoped.cancelled) {
                guard.completion.packet =
                    make_error_event(op->id, YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0);
            } else {
                assert(!scoped.timed_out);
                assert(scoped.has_value());
                if (*scoped) {
                    guard.completion.packet = make_http_event(op->id, **scoped);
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

    void cancel_all() {
        for (auto& [id, op] : ops) {
            cancel_op(*op);
        }
    }

    static void process_apply(std::shared_ptr<State>& state, Command& command, coro::Nursery& group) {
        auto& wait = command.wait;
        try {
            if (command.terminal) {
                if (state->phase == Phase::RUNNING) {
                    state->phase = Phase::STOPPING;
                }
                state->cancel_all();
                for (const auto& start : command.commands.starts) {
                    wait->result.discarded.push_back(start.op_id);
                }
                command.commands.clear();
                wait->result.idle = state->ops.empty() && state->completions.empty();
                wait->done.notify();
                return;
            }

            for (const std::uint64_t op_id : command.commands.cancels) {
                const auto it = state->ops.find(op_id);
                if (it != state->ops.end()) {
                    cancel_op(*it->second);
                }
            }

            for (auto& start : command.commands.starts) {
                const bool explicitly_cancelled =
                    std::find(command.commands.cancels.begin(), command.commands.cancels.end(), start.op_id) !=
                    command.commands.cancels.end();
                if (explicitly_cancelled) {
                    wait->result.discarded.push_back(start.op_id);
                    state->completions.push_back(AsyncHttpCompletion{
                        start.op_id,
                        make_error_event(start.op_id, YADDNSC_STATUS_CANCELLED, "the request was cancelled", 0),
                        {}});
                    state->completion_changed.notify();
                    continue;
                }
                if (state->is_stopping() || state->cancel_requested) {
                    wait->result.discarded.push_back(start.op_id);
                    continue;
                }

                auto op = std::make_shared<AsyncOp>();
                op->id = start.op_id;
                op->url = std::move(start.url);
                op->request = std::move(start.request);
                state->ops.emplace(op->id, op);
                ++state->active_tasks;
                try {
                    group.spawn_discard(run_http(state, op));
                } catch (...) {
                    --state->active_tasks;
                    state->ops.erase(op->id);
                    throw;
                }
            }
            command.commands.clear();
            wait->result.idle = state->ops.empty() && state->completions.empty();
            wait->done.notify();
        } catch (...) {
            wait->error = std::current_exception();
            wait->done.notify();
            throw;
        }
    }

    static coro::Task<void> pump_main(std::shared_ptr<State> state) {
        try {
            co_await coro::with_nursery(
                [&state](coro::Nursery& group) -> coro::Task<void> {
                    for (;;) {
                        if (state->cancel_requested || state->is_stopping()) {
                            state->cancel_all();
                        }
                        while (!state->commands.empty()) {
                            auto command = std::move(state->commands.front());
                            state->commands.pop_front();
                            process_apply(state, command, group);
                        }
                        if (state->phase == Phase::FINISHING && state->active_tasks == 0) {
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
        for (auto& command : state->commands) {
            assert(command.wait != nullptr);
            command.wait->error =
                state->error
                    ? state->error
                    : std::make_exception_ptr(std::logic_error("async HTTP pump stopped before applying commands"));
            command.wait->done.notify();
        }
        state->commands.clear();
        state->changed.notify();
        state->completion_changed.notify();
        state->finished.notify();
    }

    http::Options options;
    std::chrono::milliseconds budget;
    std::deque<Command> commands;
    std::deque<AsyncHttpCompletion> completions;
    std::map<std::uint64_t, std::shared_ptr<AsyncOp>> ops;
    coro::Notification changed;
    coro::Notification completion_changed;
    coro::Notification finished;
    std::size_t active_tasks{0};
    Phase phase{Phase::RUNNING};
    bool cancel_requested{false};
    std::exception_ptr error;
};

AsyncHttpPump::AsyncHttpPump(http::Options options, const std::chrono::milliseconds budget)
    : state_(std::make_shared<State>(std::move(options), budget)) {}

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
    auto wait = std::make_shared<ApplyWait>();
    state_->commands.push_back(Command{std::move(commands), terminal, wait});
    state_->changed.notify();
    co_await wait->done.wait();
    if (wait->error) {
        std::rethrow_exception(wait->error);
    }
    co_return std::move(wait->result);
}

void AsyncHttpPump::cancel() noexcept {
    state_->cancel_requested = true;
    state_->changed.notify();
    state_->completion_changed.notify();
}

coro::Task<void> AsyncHttpPump::finish() {
    if (state_->phase == State::Phase::RUNNING || state_->phase == State::Phase::STOPPING) {
        state_->phase = State::Phase::FINISHING;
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
