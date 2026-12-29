//
// Unit tests for quic::detail::StreamRegistry registration, failure
// notification, teardown ordering, and stale-failed stream reference counting.
//

#include "config_cmake.h"

#if YADDNSC_HAS_QUIC

#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

#include <gtest/gtest.h>

#include "infrastructure/network/quic/detail/stream_registry.h"

namespace {

using net::quic::detail::ManagedStream;
using net::quic::detail::StreamRegistry;

class FakeManagedStream final : public ManagedStream {
public:
    explicit FakeManagedStream(const bool stale_on_teardown = false, std::function<void()> on_teardown = {})
        : stale_on_teardown_(stale_on_teardown), on_teardown_(std::move(on_teardown)) {}

    void on_connection_failed(const std::optional<std::uint64_t> app_error_code) noexcept override {
        ++failed_calls_;
        last_failed_code_ = app_error_code;
    }

    [[nodiscard]] bool on_connection_teardown(const std::optional<std::uint64_t> app_error_code,
                                              const bool mark_stale_failed) noexcept override {
        ++teardown_calls_;
        last_teardown_code_ = app_error_code;
        last_mark_stale_failed_ = mark_stale_failed;
        if (on_teardown_) {
            try {
                on_teardown_();
            } catch (...) {
                // Keep noexcept test double safe.
            }
        }
        return mark_stale_failed && stale_on_teardown_;
    }

    [[nodiscard]] int failed_calls() const noexcept { return failed_calls_; }

    [[nodiscard]] std::optional<std::uint64_t> last_failed_code() const noexcept { return last_failed_code_; }

    [[nodiscard]] int teardown_calls() const noexcept { return teardown_calls_; }

    [[nodiscard]] std::optional<std::uint64_t> last_teardown_code() const noexcept { return last_teardown_code_; }

    [[nodiscard]] bool last_mark_stale_failed() const noexcept { return last_mark_stale_failed_; }

private:
    bool stale_on_teardown_{false};
    std::function<void()> on_teardown_{};
    int failed_calls_{0};
    std::optional<std::uint64_t> last_failed_code_{};
    int teardown_calls_{0};
    std::optional<std::uint64_t> last_teardown_code_{};
    bool last_mark_stale_failed_{false};
};

TEST(QuicStreamRegistryTest, AttachUnregisterAndDestroy_TracksActiveAndLiveCountsSeparately) {
    StreamRegistry registry;
    FakeManagedStream stream_a;
    FakeManagedStream stream_b;

    EXPECT_EQ(registry.active_count(), 0U);
    EXPECT_EQ(registry.live_count(), 0U);
    EXPECT_EQ(registry.stale_failed_count(), 0U);
    EXPECT_FALSE(registry.has_active_or_stale_streams());

    registry.attach_stream(0U, stream_a);
    registry.attach_stream(4U, stream_b);
    EXPECT_EQ(registry.active_count(), 2U);
    EXPECT_EQ(registry.live_count(), 2U);
    EXPECT_TRUE(registry.has_active_or_stale_streams());

    // Wrong pointer for an existing ID and unknown IDs must be ignored.
    registry.unregister_stream(0U, stream_b);
    registry.unregister_stream(99U, stream_a);
    EXPECT_EQ(registry.active_count(), 2U);
    EXPECT_EQ(registry.live_count(), 2U);

    // Unregistering removes only the active map entry; live_count drops on destruction.
    registry.unregister_stream(0U, stream_a);
    EXPECT_EQ(registry.active_count(), 1U);
    EXPECT_EQ(registry.live_count(), 2U);
    EXPECT_TRUE(registry.has_active_or_stale_streams());

    registry.on_stream_destroyed();
    EXPECT_EQ(registry.active_count(), 1U);
    EXPECT_EQ(registry.live_count(), 1U);

    registry.unregister_stream(4U, stream_b);
    EXPECT_EQ(registry.active_count(), 0U);
    EXPECT_EQ(registry.live_count(), 1U);
    EXPECT_FALSE(registry.has_active_or_stale_streams());

    registry.on_stream_destroyed();
    EXPECT_EQ(registry.live_count(), 0U);
}

TEST(QuicStreamRegistryTest, NotifyConnectionFailed_NotifiesAllRegisteredStreamsWithoutUnregistering) {
    StreamRegistry registry;
    FakeManagedStream stream_a;
    FakeManagedStream stream_b;

    registry.attach_stream(0U, stream_a);
    registry.attach_stream(4U, stream_b);

    registry.notify_connection_failed(0x42U);

    EXPECT_EQ(registry.active_count(), 2U);
    EXPECT_EQ(registry.live_count(), 2U);
    EXPECT_EQ(stream_a.failed_calls(), 1);
    EXPECT_EQ(stream_a.last_failed_code(), 0x42U);
    EXPECT_EQ(stream_b.failed_calls(), 1);
    EXPECT_EQ(stream_b.last_failed_code(), 0x42U);
}

TEST(QuicStreamRegistryTest, TeardownAll_SwapsBeforeCallbacksAndTracksStaleFailedUntilZero) {
    StreamRegistry registry;
    int callback_saw_empty = 0;

    FakeManagedStream stale_a{/*stale_on_teardown=*/true, [&]() {
                                  EXPECT_EQ(registry.active_count(), 0U);
                                  registry.unregister_stream(0U, stale_a);
                                  ++callback_saw_empty;
                              }};
    FakeManagedStream stale_b{/*stale_on_teardown=*/true};
    FakeManagedStream finished{/*stale_on_teardown=*/false};

    registry.attach_stream(0U, stale_a);
    registry.attach_stream(4U, stale_b);
    registry.attach_stream(8U, finished);

    registry.teardown_all(0x99U, /*mark_stale_failed=*/true);

    EXPECT_EQ(callback_saw_empty, 1);
    EXPECT_EQ(registry.active_count(), 0U);
    EXPECT_EQ(registry.live_count(), 3U);
    EXPECT_EQ(registry.stale_failed_count(), 2U);
    EXPECT_TRUE(registry.has_active_or_stale_streams());

    for (const auto* stream : {&stale_a, &stale_b, &finished}) {
        EXPECT_EQ(stream->teardown_calls(), 1);
        EXPECT_EQ(stream->last_teardown_code(), 0x99U);
        EXPECT_TRUE(stream->last_mark_stale_failed());
    }

    EXPECT_FALSE(registry.release_stale_failed_stream());
    EXPECT_EQ(registry.stale_failed_count(), 1U);
    EXPECT_TRUE(registry.has_active_or_stale_streams());

    EXPECT_TRUE(registry.release_stale_failed_stream());
    EXPECT_EQ(registry.stale_failed_count(), 0U);
    EXPECT_FALSE(registry.has_active_or_stale_streams());
}

TEST(QuicStreamRegistryTest, TeardownAll_WithoutMarkStaleFailed_LeavesStaleCountZero) {
    StreamRegistry registry;
    FakeManagedStream stream_a{/*stale_on_teardown=*/true};
    FakeManagedStream stream_b{/*stale_on_teardown=*/true};

    registry.attach_stream(0U, stream_a);
    registry.attach_stream(4U, stream_b);

    registry.teardown_all(std::nullopt, /*mark_stale_failed=*/false);

    EXPECT_EQ(registry.active_count(), 0U);
    EXPECT_EQ(registry.stale_failed_count(), 0U);
    EXPECT_FALSE(registry.has_active_or_stale_streams());
    EXPECT_EQ(stream_a.teardown_calls(), 1);
    EXPECT_FALSE(stream_a.last_mark_stale_failed());
    EXPECT_EQ(stream_b.teardown_calls(), 1);
    EXPECT_FALSE(stream_b.last_mark_stale_failed());
}

TEST(QuicStreamRegistryTest, AttachStream_DuplicateActiveId_Terminates) {
    EXPECT_DEATH(
        {
            StreamRegistry registry;
            FakeManagedStream stream_a;
            FakeManagedStream stream_b;
            registry.attach_stream(4U, stream_a);
            registry.attach_stream(4U, stream_b);
        },
        "");
}

}  // namespace

#endif  // YADDNSC_HAS_QUIC
