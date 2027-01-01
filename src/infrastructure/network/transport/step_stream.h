//
// net — non-blocking step-driven bidirectional I/O contract for multiplexed protocols.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_STEP_STREAM_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_STEP_STREAM_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include "coro/task.hpp"
#include "infrastructure/network/transport/io_error.h"

namespace net {

enum class StepStatus : std::uint8_t {
    OK,
    WANT_READ,
    WANT_WRITE,
    END_OF_STREAM,
    CONNECTION_FAILED,
};

struct StepResult {
    StepStatus status{StepStatus::CONNECTION_FAILED};
    std::size_t bytes{0};
};

/// Non-blocking step-driven bidirectional I/O contract for multiplexed
/// protocol engines (such as HTTP/2) that drive one transport cooperatively
/// through a single leader/follower pump.
///
/// Contract:
/// - `try_read` / `try_write` execute at most one non-blocking attempt and
///   never suspend.
/// - When `try_write` returns `WANT_WRITE`, callers must retry with the
///   same unconsumed buffer address and length (OpenSSL requirement).
/// - `wait_ready` is a cancellable coroutine checkpoint; at most one
///   `wait_ready` may be active on a StepStream at a time.
/// - Loop thread only; not thread-safe.
class StepStream {
public:
    StepStream() = default;
    StepStream(const StepStream&) = delete;
    StepStream& operator=(const StepStream&) = delete;
    StepStream(StepStream&&) = delete;
    StepStream& operator=(StepStream&&) = delete;
    virtual ~StepStream() = default;

    [[nodiscard]] virtual StepResult try_read(std::span<std::uint8_t> buf) noexcept = 0;
    [[nodiscard]] virtual StepResult try_write(std::span<const std::uint8_t> data) noexcept = 0;
    [[nodiscard]] virtual coro::Task<std::expected<void, IoError>> wait_ready(bool want_read, bool want_write) = 0;
    virtual void close() noexcept = 0;
    [[nodiscard]] virtual bool connected() const noexcept = 0;
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_STEP_STREAM_H
