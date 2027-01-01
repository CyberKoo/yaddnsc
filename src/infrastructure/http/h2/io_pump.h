//
// http/h2 — cooperative leader/follower coroutine I/O pump for HTTP/2.
//
// Zero nghttp2 dependencies: drives one net::StepStream with a single active
// I/O leader, wakes parked follower streams on state transitions, and preserves
// the exact outbound buffer (address, length) across WANT_WRITE/WANT_READ retries.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_H2_IO_PUMP_H
#define YADDNSC_INFRASTRUCTURE_HTTP_H2_IO_PUMP_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "coro/task.hpp"
#include "infrastructure/http/error.h"

namespace coro {
class CancelScope;
class Notification;
}  // namespace coro

namespace net {
class StepStream;
}  // namespace net

namespace http::detail {

class H2Session;
class H2StreamTable;

/// Coordinates cooperative non-blocking reads and writes for one HTTP/2 session.
/// Loop-thread only; not thread-safe.
class H2IoPump final {
public:
    H2IoPump(net::StepStream& stream, H2Session& session, H2StreamTable& table) noexcept;
    H2IoPump(const H2IoPump&) = delete;
    H2IoPump& operator=(const H2IoPump&) = delete;
    H2IoPump(H2IoPump&&) = delete;
    H2IoPump& operator=(H2IoPump&&) = delete;
    ~H2IoPump() noexcept;

    /// Perform one non-blocking inbound/outbound drain without suspending.
    /// Returns true if the transport and session remain usable.
    [[nodiscard]] bool probe_nonblocking();

    /// Interrupt a read-only leader so newly queued outbound frames flush promptly.
    void wake_for_write() noexcept;

    /// Drive the transport (as leader) or park (as follower) until `stream_id` finishes.
    [[nodiscard]] coro::Task<void> drive_until_stream_done(std::int32_t stream_id);

    /// Latch transport failure, fail all active streams, and wake all waiters.
    void fail_transport(const Error& error) noexcept;

    [[nodiscard]] bool is_usable() const noexcept;

    /// Best-effort non-blocking flush used when sending GOAWAY during idle close.
    void best_effort_flush_nonblocking() noexcept;

private:
    struct FlushOutcome {
        bool want_read{false};
        bool want_write{false};
    };

    struct DrainOutcome {
        bool want_read{false};
        bool want_write{false};
    };

    [[nodiscard]] FlushOutcome flush_outbound();
    [[nodiscard]] DrainOutcome drain_inbound();
    void notify_followers() noexcept;
    void wake_leader_if_needed() noexcept;

    [[nodiscard]] bool has_pending_write() const noexcept { return write_offset_ < write_buf_.size(); }

    net::StepStream& stream_;
    H2Session& session_;
    H2StreamTable& table_;

    std::vector<std::uint8_t> write_buf_;
    std::size_t write_offset_{0};

    bool leader_active_{false};
    bool leader_want_write_{false};
    std::int32_t leader_stream_id_{0};
    std::uint64_t wake_generation_{0};
    coro::CancelScope* leader_scope_{nullptr};
    std::vector<coro::Notification*> followers_;
    bool transport_failed_{false};
};

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_H2_IO_PUMP_H
