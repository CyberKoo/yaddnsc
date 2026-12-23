#include <array>
#include <charconv>
#include <chrono>
#include <climits>
#include <coroutine>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <system_error>

#include <gtest/gtest.h>
#include <unistd.h>

#include "coro/coro.h"
#include "coro/detail/pipe.h"
#include "support/platform/fd.hpp"

namespace {

struct CountingClock final : coro::Clock {
    coro::ManualClock clock;
    mutable int reads = 0;

    coro::TimePoint now() const noexcept override {
        ++reads;
        return clock.now();
    }

    bool manual() const noexcept override { return true; }

    void jump_to(coro::TimePoint time) noexcept override { clock.jump_to(time); }
};

/// Non-manual clock whose time advances only when driven by the test.
/// Lets poll-timeout tests verify exact millisecond rounding without wall time.
class SteppedClock final : public coro::Clock {
public:
    [[nodiscard]] coro::TimePoint now() const noexcept override { return now_; }

    void advance(const coro::Duration delta) noexcept { now_ += delta; }

private:
    coro::TimePoint now_{};
};

struct PollTrace {
    std::size_t fd_count = 0;
    int timeout_ms = 0;
};

[[nodiscard]] std::optional<PollTrace> parse_poll_trace(const std::string_view message) noexcept {
    constexpr std::string_view HEAD = "poll() on ";
    constexpr std::string_view MID = " fd(s), timeout ";
    if (!message.starts_with(HEAD)) {
        return std::nullopt;
    }
    const std::string_view after_head = message.substr(HEAD.size());
    std::size_t fd_count = 0;
    const auto [fd_end, fd_ec] = std::from_chars(after_head.data(), after_head.data() + after_head.size(), fd_count);
    if (fd_ec != std::errc{} || fd_end == after_head.data()) {
        return std::nullopt;
    }
    const std::string_view rest{fd_end, static_cast<std::size_t>((after_head.data() + after_head.size()) - fd_end)};
    if (!rest.starts_with(MID)) {
        return std::nullopt;
    }
    const std::string_view after_mid = rest.substr(MID.size());
    int timeout_ms = 0;
    const auto [timeout_end, timeout_ec] =
        std::from_chars(after_mid.data(), after_mid.data() + after_mid.size(), timeout_ms);
    if (timeout_ec != std::errc{} || timeout_end == after_mid.data()) {
        return std::nullopt;
    }
    return PollTrace{fd_count, timeout_ms};
}

coro::Task<int> forty_two() {
    co_return 42;
}

}  // namespace

TEST(Loop, LiveLoopsKeepInboxAndWakeStateIndependent) {
    coro::Loop first;
    coro::ManualClock clock;
    coro::Loop second{clock};
    bool first_posted = false;
    bool second_posted = false;
    first.post([&first_posted] { first_posted = true; });
    second.post([&second_posted] { second_posted = true; });
    EXPECT_EQ(coro::run(first, forty_two()), 42);
    EXPECT_TRUE(first_posted);
    EXPECT_FALSE(second_posted);
    EXPECT_EQ(coro::run(second, forty_two()), 42);
    EXPECT_TRUE(second_posted);
}

TEST(FdWait, ClosedNonnegativeDescriptor_IsRejectedInBothDirections) {
    for (const bool writable : {false, true}) {
        coro::Loop loop;
        auto [read_end, write_end] = coro::detail::make_pipe();
        ASSERT_TRUE(read_end);
        ASSERT_TRUE(write_end);
        const int fd = read_end.get();
        read_end.reset();
        std::error_code observed{};
        auto root = [fd, writable, &observed]() -> coro::Task<void> {
            // A closed fd resolves through the error_code channel, like every
            // other failure of the wait.
            observed = co_await (writable ? coro::wait_writable(fd) : coro::wait_readable(fd));
        };
        EXPECT_NO_THROW(coro::run(loop, root()));
        EXPECT_EQ(observed, std::make_error_code(std::errc::bad_file_descriptor));
    }
}

TEST(FdWait, Hangup_RemainsReadinessRatherThanAnInvalidDescriptor) {
    coro::Loop loop;
    auto [read_end, write_end] = coro::detail::make_pipe();
    ASSERT_TRUE(read_end);
    ASSERT_TRUE(write_end);
    write_end.reset();
    auto root = [fd = read_end.get()]() -> coro::Task<void> {
        // Hangup arrives as readiness: the wait resolves successfully.
        EXPECT_FALSE(co_await coro::wait_readable(fd));
    };
    EXPECT_NO_THROW(coro::run(loop, root()));
}

TEST(Loop, TimerFreeReadyWork_DoesNotReadClock) {
    CountingClock clock;
    coro::Loop loop{clock};
    auto root = []() -> coro::Task<void> {
        for (int i = 0; i < 8; ++i) {
            EXPECT_EQ(co_await forty_two(), 42);
            co_await coro::checkpoint();
        }
    };
    coro::run(loop, root());
    EXPECT_EQ(clock.reads, 0);
}

TEST(Loop, TimersAddedAfterTimerFreeTurns_StillAdvanceAndFire) {
    using namespace std::chrono_literals;
    CountingClock clock;
    coro::Loop loop{clock};
    auto root = [&]() -> coro::Task<void> {
        for (int i = 0; i < 2; ++i) {
            co_await coro::checkpoint();
            const int before = clock.reads;
            co_await coro::sleep_for(5ms);
            EXPECT_GT(clock.reads, before);
        }
    };
    coro::run(loop, root());
    EXPECT_EQ(clock.clock.now(), coro::TimePoint{} + 10ms);
}

TEST(Loop, SequentialLoopsRunIndependently) {
    {
        coro::Loop first;
        EXPECT_EQ(coro::run(first, forty_two()), 42);
    }
    coro::Loop second;
    EXPECT_EQ(coro::run(second, forty_two()), 42);
}

TEST(Loop, ManualClockWithoutTimers_BlocksInPollInsteadOfSpinning) {
    auto [read_end, write_end] = coro::detail::make_pipe();
    ASSERT_TRUE(read_end);
    ASSERT_TRUE(write_end);

    struct Probe {
        int write_fd;
        int polls_with_pipe = 0;
        std::optional<int> idle_timeout_ms = std::nullopt;
        bool woke = false;
    };

    coro::ManualClock clock;
    Probe probe{write_end.get()};
    coro::Loop loop{clock};
    loop.set_trace_sink(
        [](void* context, const std::string_view message, const std::source_location&) noexcept {
            auto& state = *static_cast<Probe*>(context);
            const auto poll = parse_poll_trace(message);
            if (!poll.has_value() || poll->fd_count != 2U) {
                return;
            }
            ++state.polls_with_pipe;
            // The first poll after registering the fd may be the non-blocking
            // post-drain scan (timeout 0). Once idle, poll() must block (-1).
            // Wake the pipe before ::poll() blocks — or on the second poll so a
            // spinning regression still terminates and fails the assertion.
            if (!state.woke && (poll->timeout_ms < 0 || state.polls_with_pipe >= 2)) {
                state.idle_timeout_ms = poll->timeout_ms;
                state.woke = true;
                const char byte = 'w';
                [[maybe_unused]] const auto written = ::write(state.write_fd, &byte, 1);
            }
        },
        &probe);

    auto root = [fd = read_end.get()]() -> coro::Task<void> { EXPECT_FALSE(co_await coro::wait_readable(fd)); };
    EXPECT_NO_THROW(coro::run(loop, root()));
    loop.set_trace_sink(nullptr, nullptr);

    ASSERT_TRUE(probe.idle_timeout_ms.has_value());
    EXPECT_EQ(*probe.idle_timeout_ms, -1);
}

TEST(Loop, SubmillisecondRemainingDelay_RoundsUpPollTimeout) {
    struct Case {
        coro::Duration delay;
        int expected_timeout_ms;
    };

    const std::array<Case, 6> cases{{
        {std::chrono::nanoseconds{1}, 1},
        {std::chrono::microseconds{999}, 1},
        {std::chrono::microseconds{1000}, 1},
        {std::chrono::microseconds{1001}, 2},
        {std::chrono::microseconds{5500}, 6},
        {std::chrono::milliseconds{INT_MAX} + std::chrono::seconds{1}, INT_MAX},
    }};

    for (const auto& test_case : cases) {
        SCOPED_TRACE(test_case.delay.count());
        auto [read_end, write_end] = coro::detail::make_pipe();
        ASSERT_TRUE(read_end);
        ASSERT_TRUE(write_end);

        struct Probe {
            SteppedClock& clock;
            int write_fd;
            coro::Duration advance_by;
            int polls_with_pipe = 0;
            std::optional<int> idle_timeout_ms = std::nullopt;
            bool woke = false;
        };

        SteppedClock clock;
        Probe probe{clock, write_end.get(), test_case.delay};
        coro::Loop loop{clock};
        loop.set_trace_sink(
            [](void* context, const std::string_view message, const std::source_location&) noexcept {
                auto& state = *static_cast<Probe*>(context);
                const auto poll = parse_poll_trace(message);
                if (!poll.has_value() || poll->fd_count != 2U) {
                    return;
                }
                ++state.polls_with_pipe;
                // Advance the stepped clock and wake the pipe before ::poll()
                // executes, so ::poll() returns immediately without wall-time
                // waiting and the armed timer fires on the next loop turn.
                if (!state.woke && (poll->timeout_ms != 0 || state.polls_with_pipe >= 2)) {
                    state.idle_timeout_ms = poll->timeout_ms;
                    state.woke = true;
                    state.clock.advance(state.advance_by);
                    const char byte = 'w';
                    [[maybe_unused]] const auto written = ::write(state.write_fd, &byte, 1);
                }
            },
            &probe);

        auto root = [delay = test_case.delay, fd = read_end.get()]() -> coro::Task<void> {
            co_await coro::with_nursery([delay, fd](coro::Nursery& group) -> coro::Task<void> {
                group.spawn_discard(
                    [](const coro::Duration wait) -> coro::Task<void> { co_await coro::sleep_for(wait); }(delay));
                group.spawn_discard([](const int pipe_fd) -> coro::Task<void> {
                    EXPECT_FALSE(co_await coro::wait_readable(pipe_fd));
                }(fd));
                co_return;
            });
        };

        EXPECT_NO_THROW(coro::run(loop, root()));
        loop.set_trace_sink(nullptr, nullptr);

        ASSERT_TRUE(probe.idle_timeout_ms.has_value());
        EXPECT_EQ(*probe.idle_timeout_ms, test_case.expected_timeout_ms);
    }
}
