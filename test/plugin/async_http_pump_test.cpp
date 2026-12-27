// Direct regression tests for the async HTTP pump's stopping boundary on a
// manual clock, covering zero-allocation finish, in-flight cancellation drain,
// global cancellation, and stopping/finished admission rules.
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <yaddnsc/sdk/driver_abi.h>

#include "coro/coro.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/transport/stream.h"
#include "infrastructure/plugin/async/http.h"
#include "infrastructure/plugin/async/services.h"
#include "mocks/allocation_fault.h"
#include "mocks/null_logger.h"

namespace {

using namespace std::chrono_literals;

thread_local int allocations_before_failure = -1;
thread_local bool measure_allocations = false;
thread_local std::size_t measured_allocations = 0;

void allocation_hook(std::size_t /*size*/) {
    if (measure_allocations) {
        ++measured_allocations;
    }
    if (allocations_before_failure == 0) {
        allocations_before_failure = -1;
        throw std::bad_alloc{};
    }
    if (allocations_before_failure > 0) {
        --allocations_before_failure;
    }
}

// Fail the first allocation after all participating coroutine frames exist.
class FinishAllocationWindow {
public:
    FinishAllocationWindow() noexcept {
        measured_allocations = 0;
        measure_allocations = true;
        allocations_before_failure = 0;
    }

    FinishAllocationWindow(const FinishAllocationWindow&) = delete;
    FinishAllocationWindow& operator=(const FinishAllocationWindow&) = delete;

    ~FinishAllocationWindow() noexcept {
        allocations_before_failure = -1;
        measure_allocations = false;
    }
};

[[maybe_unused]] const bool allocation_hook_armed = [] {
    test::set_allocation_fault_hook(&allocation_hook);
    return true;
}();

plugin::AsyncStepCommands start_commands(const std::uint64_t op_id) {
    plugin::AsyncStepCommands commands;
    plugin::AsyncStartCommand start;
    start.op_id = op_id;
    start.url = "http://127.0.0.1/held";
    commands.starts.push_back(std::move(start));
    return commands;
}

struct StreamObservation {
    coro::Notification reading;
    int cancellations{0};
    int closes{0};
};

// The request reaches read_some and parks there until its cancellation scope
// fires. The one-hour sleep is only a deterministic fallback: a broken finish
// path advances the manual clock to the exchange budget instead of hanging.
class HoldingStream final : public net::Stream {
public:
    explicit HoldingStream(std::shared_ptr<StreamObservation> observation) : observation_(std::move(observation)) {}

    [[nodiscard]] coro::Task<std::expected<void, net::IoError>> ensure_connected() override { co_return {}; }

    [[nodiscard]] coro::Task<std::expected<std::size_t, net::IoError>> read_some(
        std::span<std::uint8_t> buffer) override {
        if (buffer.empty()) {
            co_return 0;
        }
        observation_->reading.notify();
        try {
            co_await coro::sleep_for(1h);
        } catch (const coro::Cancelled&) {
            ++observation_->cancellations;
            throw;
        }
        co_return std::unexpected(net::IoError::END_OF_STREAM);
    }

    [[nodiscard]] coro::Task<std::expected<void, net::IoError>> read_exact(std::span<std::uint8_t> buffer) override {
        if (buffer.empty()) {
            co_return {};
        }
        co_return std::unexpected(net::IoError::END_OF_STREAM);
    }

    [[nodiscard]] coro::Task<std::expected<void, net::IoError>> send_all(std::span<const std::uint8_t>) override {
        co_return {};
    }

    void close() noexcept override { ++observation_->closes; }

    [[nodiscard]] bool connected() const noexcept override { return true; }

private:
    std::shared_ptr<StreamObservation> observation_;
};

class HoldingFactory final : public net::StreamFactory {
public:
    explicit HoldingFactory(std::shared_ptr<StreamObservation> observation) : observation_(std::move(observation)) {}

    [[nodiscard]] std::unique_ptr<net::Stream> create_tls(domain::InetAddress, std::uint16_t,
                                                          const net::ConnectOptions&, const net::TlsOptions&,
                                                          std::shared_ptr<const net::TlsContext>) override {
        ++tls_calls;
        return std::make_unique<HoldingStream>(observation_);
    }

    [[nodiscard]] std::unique_ptr<net::Stream> create_tcp(domain::InetAddress, std::uint16_t,
                                                          const net::ConnectOptions&) override {
        ++tcp_calls;
        return std::make_unique<HoldingStream>(observation_);
    }

    int tls_calls{0};
    int tcp_calls{0};

private:
    std::shared_ptr<StreamObservation> observation_;
};

TEST(AsyncHttpPump, FinishWithoutCommandsDoesNotAllocate) {
    coro::ManualClock clock;
    coro::Loop loop{clock};
    std::exception_ptr finish_error;
    std::size_t allocations = 0;
    auto root = [&]() -> coro::Task<void> {
        co_await coro::with_nursery(
            [&](coro::Nursery& group) -> coro::Task<void> {
                plugin::AsyncHttpPump pump{http::Options{}, 30s};
                const auto binding = pump.bind(group);
                const auto applied = pump.apply({}, false);
                EXPECT_TRUE(applied.idle);
                EXPECT_TRUE(applied.discarded.empty());
                auto finish = pump.finish();
                {
                    FinishAllocationWindow window;
                    try {
                        co_await std::move(finish);
                    } catch (...) {
                        finish_error = std::current_exception();
                    }
                    allocations = measured_allocations;
                }
                EXPECT_EQ(finish_error, nullptr);
                EXPECT_EQ(allocations, 0u);
                co_await pump.finish();
            },
            coro::NurseryPolicy::SUPERVISOR);
    };
    coro::run(loop, root());
    EXPECT_EQ(clock.now(), coro::TimePoint{});
}

TEST(AsyncHttpPump, FinishCancelsAndJoinsInFlightHttp) {
    auto observation = std::make_shared<StreamObservation>();
    auto factory = std::make_shared<HoldingFactory>(observation);
    http::Options options;
    options.factory = factory;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    const auto started_at = clock.now();
    int cancellations = 0;
    int closes = 0;
    bool cancelled_completion = false;
    auto root = [&]() -> coro::Task<void> {
        co_await coro::with_nursery(
            [&](coro::Nursery& group) -> coro::Task<void> {
                plugin::AsyncHttpPump pump{std::move(options), 30s};
                const auto binding = pump.bind(group);
                const auto applied = pump.apply(start_commands(1), false);
                EXPECT_FALSE(applied.idle);
                co_await observation->reading.wait();
                co_await pump.finish();
                cancellations = observation->cancellations;
                closes = observation->closes;
                auto completion = co_await pump.next_completion();
                EXPECT_TRUE(completion.has_value());
                if (completion.has_value()) {
                    EXPECT_EQ(completion->op_id, 1u);
                    EXPECT_EQ(completion->defect, nullptr);
                    EXPECT_NE(completion->packet, nullptr);
                    if (completion->packet != nullptr) {
                        EXPECT_EQ(completion->packet->event().status, YADDNSC_STATUS_CANCELLED);
                        cancelled_completion = completion->packet->event().status == YADDNSC_STATUS_CANCELLED;
                    }
                }
                const auto next = co_await pump.next_completion();
                EXPECT_FALSE(next.has_value());
            },
            coro::NurseryPolicy::SUPERVISOR);
    };
    coro::run(loop, root());
    EXPECT_EQ(factory->tcp_calls, 1);
    EXPECT_EQ(factory->tls_calls, 0);
    EXPECT_EQ(cancellations, 1);
    EXPECT_EQ(closes, 1);
    EXPECT_TRUE(cancelled_completion);
    EXPECT_EQ(clock.now(), started_at);
}

TEST(AsyncHttpPump, FinishRejectsLateApplyWithoutStartingHttp) {
    auto observation = std::make_shared<StreamObservation>();
    auto factory = std::make_shared<HoldingFactory>(observation);
    http::Options options;
    options.factory = factory;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    bool has_completion = true;
    bool late_apply_rejected = false;
    auto root = [&]() -> coro::Task<void> {
        co_await coro::with_nursery(
            [&](coro::Nursery& group) -> coro::Task<void> {
                plugin::AsyncHttpPump pump{std::move(options), 30s};
                const auto binding = pump.bind(group);
                co_await pump.finish();
                EXPECT_EQ(factory->tcp_calls, 0);
                EXPECT_EQ(factory->tls_calls, 0);
                has_completion = (co_await pump.next_completion()).has_value();
                EXPECT_FALSE(has_completion);
                try {
                    [[maybe_unused]] const auto rejected = pump.apply(start_commands(2), false);
                } catch (const std::logic_error&) {
                    late_apply_rejected = true;
                } catch (...) {
                }
                EXPECT_TRUE(late_apply_rejected);
            },
            coro::NurseryPolicy::SUPERVISOR);
    };
    coro::run(loop, root());
    EXPECT_EQ(factory->tcp_calls, 0);
    EXPECT_EQ(factory->tls_calls, 0);
    EXPECT_FALSE(has_completion);
    EXPECT_TRUE(late_apply_rejected);
    EXPECT_EQ(clock.now(), coro::TimePoint{});
}

TEST(AsyncHttpPump, GlobalCancelBeforeApplyDoesNotStartHttp) {
    auto observation = std::make_shared<StreamObservation>();
    auto factory = std::make_shared<HoldingFactory>(observation);
    http::Options options;
    options.factory = factory;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    plugin::AsyncHttpPump::ApplyResult applied;
    bool has_completion = true;
    auto root = [&]() -> coro::Task<void> {
        co_await coro::with_nursery(
            [&](coro::Nursery& group) -> coro::Task<void> {
                plugin::AsyncHttpPump pump{std::move(options), 30s};
                const auto binding = pump.bind(group);
                pump.cancel();
                applied = pump.apply(start_commands(1), false);
                EXPECT_TRUE(applied.idle);
                EXPECT_EQ(applied.discarded, std::vector<std::uint64_t>{1});
                EXPECT_EQ(factory->tcp_calls, 0);
                EXPECT_EQ(factory->tls_calls, 0);
                has_completion = (co_await pump.next_completion()).has_value();
                EXPECT_FALSE(has_completion);
                co_await pump.finish();
            },
            coro::NurseryPolicy::SUPERVISOR);
    };
    coro::run(loop, root());
    EXPECT_EQ(factory->tcp_calls, 0);
    EXPECT_EQ(factory->tls_calls, 0);
    EXPECT_FALSE(has_completion);
    EXPECT_EQ(clock.now(), coro::TimePoint{});
}

TEST(AsyncHttpPump, TerminalApplyKeepsStoppingBatchAdmissionWithoutStartingHttp) {
    auto observation = std::make_shared<StreamObservation>();
    auto factory = std::make_shared<HoldingFactory>(observation);
    http::Options options;
    options.factory = factory;
    coro::ManualClock clock;
    coro::Loop loop{clock};
    plugin::AsyncHttpPump::ApplyResult terminal_applied;
    plugin::AsyncHttpPump::ApplyResult stopping_applied;
    auto root = [&]() -> coro::Task<void> {
        co_await coro::with_nursery(
            [&](coro::Nursery& group) -> coro::Task<void> {
                plugin::AsyncHttpPump pump{std::move(options), 30s};
                const auto binding = pump.bind(group);
                terminal_applied = pump.apply(start_commands(1), true);
                EXPECT_TRUE(terminal_applied.idle);
                EXPECT_EQ(terminal_applied.discarded, std::vector<std::uint64_t>{1});
                stopping_applied = pump.apply(start_commands(2), false);
                EXPECT_TRUE(stopping_applied.idle);
                EXPECT_EQ(stopping_applied.discarded, std::vector<std::uint64_t>{2});
                EXPECT_EQ(factory->tcp_calls, 0);
                EXPECT_EQ(factory->tls_calls, 0);
                co_await pump.finish();
                const auto completion = co_await pump.next_completion();
                EXPECT_FALSE(completion.has_value());
            },
            coro::NurseryPolicy::SUPERVISOR);
    };
    coro::run(loop, root());
    EXPECT_EQ(factory->tcp_calls, 0);
    EXPECT_EQ(factory->tls_calls, 0);
    EXPECT_EQ(clock.now(), coro::TimePoint{});
}

TEST(AsyncHttpPump, AsyncServicesRecordsAllocationFailureAsHostDefect) {
    NullLogger logger;
    std::atomic<bool> cancelled{false};
    plugin::HostAsyncServicesContext services{logger, cancelled};
    plugin::AsyncStepCommands commands;
    const plugin::HostAsyncServicesContext::StepScope scope{services, plugin::HostAsyncServicesContext::Phase::BEGIN,
                                                            &commands};

    constexpr std::string_view url{"https://example.invalid/very-long-update-endpoint-path-exceeding-sso"};
    yaddnsc_http_request request{};
    request.struct_size = static_cast<std::uint32_t>(sizeof(request));
    request.url = {url.data(), url.size()};
    request.method = YADDNSC_HTTP_GET;
    yaddnsc_error error{};
    error.struct_size = static_cast<std::uint32_t>(sizeof(error));
    std::uint64_t op_id = 0xdeadbeef;  // NOLINT: sentinel; must be overwritten

    yaddnsc_status status = YADDNSC_STATUS_OK;
    {
        FinishAllocationWindow window;
        status = services.services().http_start(services.services().context, &request, &op_id, &error);
    }

    EXPECT_EQ(status, YADDNSC_STATUS_INTERNAL_ERROR);
    EXPECT_EQ(op_id, 0u);
    EXPECT_TRUE(commands.starts.empty());
    EXPECT_THROW(services.rethrow_defect(), std::bad_alloc);
}

}  // namespace
