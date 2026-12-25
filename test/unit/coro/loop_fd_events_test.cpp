//
// Coroutine runtime — fd readiness events and loop teardown.
//
// Two zero-coverage surfaces of the reworked loop:
//
//   - describe_poll_events(), the trace formatter behind every fd trace site.
//     It is reachable only when a trace sink is installed AND an fd is
//     registered, so the existing trace tests never reached it.
//   - the orphan-inbox drain in ~Loop(). A node posted after the loop has
//     stopped polling never runs; it is released through its dispose hook.
//     Nothing posted that late ever exercised it.
//
// The event arms are driven with real descriptors — a pipe whose peer closed
// (POLLHUP), a descriptor closed after registration (POLLNVAL) — and the trace
// assertions check the rendered event names, which is the diagnostic output
// itself rather than a side effect.
//
// Nothing here needs a network, a clock or a worker pool.
//

#include <algorithm>
#include <atomic>
#include <coroutine>
#include <functional>
#include <source_location>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "coro/coro.h"
#include "coro/detail/pipe.h"
#include "support/platform/fd.hpp"

namespace {

/// Collected trace lines, so a test can assert on the rendered event names.
struct TraceRecorder {
    std::vector<std::string> lines;
};

void record_trace(void* context, std::string_view message, const std::source_location& /*where*/) noexcept {
    static_cast<TraceRecorder*>(context)->lines.emplace_back(message);
}

[[nodiscard]] bool any_line_contains(const TraceRecorder& recorder, std::string_view needle) {
    return std::any_of(recorder.lines.begin(), recorder.lines.end(),
                       [needle](const std::string& line) { return line.find(needle) != std::string::npos; });
}

/// A trace sink is a diagnostic channel, not a behaviour switch: install one
/// where the event name itself is under test.
///
/// The recorder is declared BEFORE the loop on purpose: members are destroyed
/// in reverse declaration order, so this makes ~Loop() run first. The loop
/// still emits traces while tearing down (closing the self-pipe calls
/// remove_fd), and a sink installed on a dead recorder would be a
/// heap-use-after-free.
class TracingLoop {
private:
    TraceRecorder recorder_;
    coro::Loop loop_;

public:
    TracingLoop() { loop_.set_trace_sink(&record_trace, &recorder_); }

    [[nodiscard]] coro::Loop& loop() noexcept { return loop_; }

    [[nodiscard]] const TraceRecorder& recorder() const noexcept { return recorder_; }
};

}  // namespace

// ---------------------------------------------------------------------------
// fd readiness events, observed through the trace
// ---------------------------------------------------------------------------

TEST(FdWaitEvents, RegisteringADescriptor_TracesTheRequestedEvents) {
    TracingLoop tracing;
    auto [read_end, write_end] = coro::detail::make_pipe();
    ASSERT_TRUE(read_end);
    ASSERT_TRUE(write_end);
    // A readable descriptor, so the wait completes instead of parking the loop.
    const char byte = 'x';
    ASSERT_EQ(::write(write_end.get(), &byte, 1), 1);

    auto root = [fd = read_end.get()]() -> coro::Task<void> {
        const std::error_code ec = co_await coro::wait_readable(fd);
        EXPECT_FALSE(ec);
    };
    EXPECT_NO_THROW(coro::run(tracing.loop(), root()));

    EXPECT_TRUE(any_line_contains(tracing.recorder(), "Registered fd"));
    EXPECT_TRUE(any_line_contains(tracing.recorder(), "POLLIN"))
        << "rendered events: " << tracing.recorder().lines.size() << " trace line(s)";
}

TEST(FdWaitEvents, PeerHangup_RendersPollhupAndStaysReadiness) {
    TracingLoop tracing;
    auto [read_end, write_end] = coro::detail::make_pipe();
    ASSERT_TRUE(read_end);
    write_end.reset();  // peer gone: reads report POLLHUP

    auto root = [fd = read_end.get()]() -> coro::Task<void> {
        // A hangup is readiness, not an invalid descriptor: the wait resolves.
        EXPECT_FALSE(co_await coro::wait_readable(fd));
    };
    EXPECT_NO_THROW(coro::run(tracing.loop(), root()));

    EXPECT_TRUE(any_line_contains(tracing.recorder(), "POLLHUP")) << "hangup must reach the trace renderer as POLLHUP";
    // The ready-path trace is the one that formats the *reported* events.
    EXPECT_TRUE(any_line_contains(tracing.recorder(), "ready:"));
}

TEST(FdWaitEvents, DescriptorClosedAfterRegistration_ResolvesBadDescriptorAndRendersPollnval) {
    TracingLoop tracing;
    auto [read_end, write_end] = coro::detail::make_pipe();
    ASSERT_TRUE(read_end);
    ASSERT_TRUE(write_end);
    const int fd = read_end.get();

    // Deterministic ordering: the close runs as a posted closure on the loop
    // thread, which processes its inbox after this frame has registered the
    // descriptor. The next poll therefore reports POLLNVAL for it — no sleep,
    // no race on a timer.
    std::error_code observed{};
    auto root = [&tracing, fd, &observed]() -> coro::Task<void> {
        tracing.loop().post([fd] { ::close(fd); });
        observed = co_await coro::wait_readable(fd);
    };
    EXPECT_NO_THROW(coro::run(tracing.loop(), root()));
    EXPECT_EQ(observed, std::make_error_code(std::errc::bad_file_descriptor));

    EXPECT_TRUE(any_line_contains(tracing.recorder(), "POLLNVAL"))
        << "a descriptor closed under the loop must render as POLLNVAL";
}

// ---------------------------------------------------------------------------
// ~Loop orphan drain
// ---------------------------------------------------------------------------

TEST(LoopTeardown, PostedAfterShutdown_IsReleasedWithoutRunning) {
    std::atomic<bool> ran{false};
    {
        coro::Loop loop;
        EXPECT_EQ(coro::run(loop, []() -> coro::Task<int> { co_return 42; }()), 42);
        // The loop has stopped polling. This node can never run: ~Loop must
        // release it through its dispose hook instead of leaving it in the
        // inbox, and must not invoke the callback.
        loop.post([&ran] { ran.store(true, std::memory_order_release); });
        EXPECT_FALSE(ran.load(std::memory_order_acquire));
    }
    EXPECT_FALSE(ran.load(std::memory_order_acquire)) << "a node orphaned at teardown must be disposed, never run";
}

TEST(LoopTeardown, PostedBeforeShutdown_StillRuns) {
    // The counterpart to the case above: the same post() call, but the loop
    // polls once more, so the node runs through its normal path. Without this
    // the teardown test would pass even if post() stopped reaching the inbox.
    std::atomic<bool> ran{false};
    coro::Loop loop;
    loop.post([&ran] { ran.store(true, std::memory_order_release); });
    EXPECT_EQ(coro::run(loop, []() -> coro::Task<int> { co_return 42; }()), 42);
    EXPECT_TRUE(ran.load(std::memory_order_acquire));
}

// ---------------------------------------------------------------------------
// Paced I/O scanning inside a long ready chain
// ---------------------------------------------------------------------------

namespace {

struct PollProgress {
    int step = -1;
    bool child_done = false;
};

/// Named coroutine rather than a capturing lambda: a lambda coroutine would keep
/// reading its temporary closure after the call expression that made it ended.
coro::Task<void> wait_for_readable_then_mark(int fd, PollProgress& progress) {
    const std::error_code ec = co_await coro::wait_readable(fd);
    EXPECT_FALSE(ec);
    progress.child_done = true;
}

}  // namespace

TEST(PollBudget, LongReadyChain_ScansFdsWithoutBlocking) {
    TracingLoop tracing;
    auto [read_end, write_end] = coro::detail::make_pipe();
    ASSERT_TRUE(read_end);
    ASSERT_TRUE(write_end);
    const char byte = 'x';

    PollProgress progress;
    const int fd = read_end.get();
    auto body = [&](coro::Nursery& nursery) -> coro::Task<void> {
        nursery.spawn_discard(wait_for_readable_then_mark(fd, progress));
        // Two batches first: the child registers and poll() runs once with the
        // descriptor still empty, so the fd-table revision is already synced when
        // the chain starts. Only the paced scan can report the readiness after
        // this write.
        co_await coro::checkpoint();
        co_await coro::checkpoint();
        EXPECT_EQ(::write(write_end.get(), &byte, 1), 1);
        // A self-refilling chain: without the paced scan this descriptor would
        // only be observed after the loop returns to a blocking poll.
        for (int step = 0; step < 400; ++step) {
            if (progress.child_done) {
                break;
            }
            progress.step = step;
            co_await coro::checkpoint();
        }
        if (!progress.child_done) {
            // Liveness only, and never reached while the paced scan works: a scan
            // regression would otherwise park this child forever. The verdict
            // stays with the frame index asserted below.
            EXPECT_EQ(::write(write_end.get(), &byte, 1), 1);
        }
    };
    coro::run(tracing.loop(), coro::with_nursery(body));

    RecordProperty("chain_step", progress.step);
    EXPECT_TRUE(progress.child_done) << "the paced scan must service the descriptor inside the chain";
    // Past the first few batches (so the scan really was paced) but well before
    // the chain would have ended on its own.
    EXPECT_GT(progress.step, 32);
    EXPECT_LT(progress.step, 128);
    EXPECT_TRUE(any_line_contains(tracing.recorder(), "timeout 0 ms")) << "the in-chain scan must be non-blocking";
}

TEST(PollBudget, NewFdRegistration_PollsAheadOfTheFrameBudget) {
    TracingLoop tracing;
    auto [read_end, write_end] = coro::detail::make_pipe();
    ASSERT_TRUE(read_end);
    ASSERT_TRUE(write_end);
    const char byte = 'x';
    ASSERT_EQ(::write(write_end.get(), &byte, 1), 1);

    PollProgress progress;
    const int fd = read_end.get();
    auto body = [&](coro::Nursery& nursery) -> coro::Task<void> {
        nursery.spawn_discard(wait_for_readable_then_mark(fd, progress));
        // The child's registration changes the fd table; that revision must win
        // over the frame budget, so the readiness is seen almost immediately
        // instead of after the next paced scan.
        for (int step = 0; step < 400; ++step) {
            if (progress.child_done) {
                break;
            }
            progress.step = step;
            co_await coro::checkpoint();
        }
    };
    coro::run(tracing.loop(), coro::with_nursery(body));

    RecordProperty("chain_step", progress.step);
    EXPECT_TRUE(progress.child_done);
    EXPECT_GE(progress.step, 0);
    EXPECT_LE(progress.step, 4) << "a new registration must force a scan ahead of the frame budget";
}

TEST(FdWait, WaitReadOrWrite_WakesOnReadableOrWritable) {
    coro::Loop loop;
    auto [read_end, write_end] = coro::detail::make_pipe();
    ASSERT_TRUE(read_end);
    ASSERT_TRUE(write_end);

    const char byte = 'z';
    ASSERT_EQ(::write(write_end.get(), &byte, 1), 1);

    std::error_code read_ec;
    std::error_code write_ec;
    const int rfd = read_end.get();
    const int wfd = write_end.get();
    auto task = [&]() -> coro::Task<void> {
        read_ec = co_await coro::wait_read_or_write(rfd);
        write_ec = co_await coro::wait_read_or_write(wfd);
    };
    coro::run(loop, task());

    EXPECT_FALSE(read_ec);
    EXPECT_FALSE(write_ec);
}
