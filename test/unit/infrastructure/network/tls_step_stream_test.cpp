//
// Zero-wall-clock unit tests for net::Stream defaults and net::TlsStream's
// StepStream adapter pre-connect / cancellation contracts.
//

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include <gtest/gtest.h>

#include "coro/coro.h"
#include "domain/network/inet_address.h"
#include "infrastructure/network/tls/stream.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/step_stream.h"
#include "infrastructure/network/transport/stream.h"

namespace {

class PlainStubStream final : public net::Stream {
public:
    coro::Task<std::expected<void, net::IoError>> ensure_connected() override { co_return {}; }

    coro::Task<std::expected<std::size_t, net::IoError>> read_some(std::span<std::uint8_t> /*buf*/) override {
        co_return 0;
    }

    coro::Task<std::expected<void, net::IoError>> read_exact(std::span<std::uint8_t> /*buf*/) override { co_return {}; }

    coro::Task<std::expected<void, net::IoError>> send_all(std::span<const std::uint8_t> /*data*/) override {
        co_return {};
    }

    void close() noexcept override {}

    bool connected() const noexcept override { return false; }
};

[[nodiscard]] domain::InetAddress loopback_v4() {
    const auto address = domain::InetAddress::parse("127.0.0.1");
    EXPECT_TRUE(address.has_value());
    return address.value_or(domain::InetAddress{});
}

TEST(TlsStepStream, StreamBaseDefaults_AreEmptyAndNull) {
    PlainStubStream stub;
    EXPECT_TRUE(stub.negotiated_alpn().empty());
    EXPECT_EQ(stub.as_step_stream(), nullptr);
}

TEST(TlsStepStream, TlsStreamPreConnect_ReportsDisconnectedAndFailsStepOps) {
    net::TlsStream stream{loopback_v4(), 443, nullptr};
    EXPECT_TRUE(stream.negotiated_alpn().empty());
    EXPECT_FALSE(stream.connected());

    net::StepStream* step = stream.as_step_stream();
    ASSERT_NE(step, nullptr);
    EXPECT_FALSE(step->connected());

    std::array<std::uint8_t, 16> read_buf{};
    const auto read_res = step->try_read(read_buf);
    EXPECT_EQ(read_res.status, net::StepStatus::CONNECTION_FAILED);
    EXPECT_EQ(read_res.bytes, 0U);

    const auto empty_read_res = step->try_read({});
    EXPECT_EQ(empty_read_res.status, net::StepStatus::CONNECTION_FAILED);
    EXPECT_EQ(empty_read_res.bytes, 0U);

    const std::array<std::uint8_t, 4> write_buf{1, 2, 3, 4};
    const auto write_res = step->try_write(write_buf);
    EXPECT_EQ(write_res.status, net::StepStatus::CONNECTION_FAILED);
    EXPECT_EQ(write_res.bytes, 0U);

    const auto empty_write_res = step->try_write({});
    EXPECT_EQ(empty_write_res.status, net::StepStatus::CONNECTION_FAILED);
    EXPECT_EQ(empty_write_res.bytes, 0U);

    coro::ManualClock clock;
    coro::Loop loop{clock};
    std::expected<void, net::IoError> wait_result{};
    auto wait_task = [&]() -> coro::Task<void> { wait_result = co_await step->wait_ready(true, false); };
    coro::run(loop, wait_task());
    ASSERT_FALSE(wait_result.has_value());
    EXPECT_EQ(wait_result.error(), net::IoError::CONNECTION_FAILED);
}

TEST(TlsStepStream, WaitReady_PreCancelledScope_ThrowsCancelled) {
    net::TlsStream stream{loopback_v4(), 443, nullptr};
    net::StepStream* step = stream.as_step_stream();
    ASSERT_NE(step, nullptr);

    coro::ManualClock clock;
    coro::Loop loop{clock};
    bool cancelled = false;
    auto task = [&]() -> coro::Task<void> {
        const auto outcome = co_await coro::with_cancel_scope([&](coro::CancelScope& scope) -> coro::Task<void> {
            scope.cancel();
            [[maybe_unused]] const auto waited = co_await step->wait_ready(true, false);
        });
        cancelled = outcome.cancelled;
    };
    coro::run(loop, task());
    EXPECT_TRUE(cancelled);
}

}  // namespace
