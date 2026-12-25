//
// Coroutine runtime — centralized loop trace formatter and sink dispatcher.
//
// Single responsibility: the ONLY module inside src/coro/ that formats trace
// messages or invokes Loop::TraceSink. Core loop data structures and reactors
// remain free of formatting and diagnostic dependencies.
//

#ifndef YADDNSC_CORO_DETAIL_LOOP_TRACER_H
#define YADDNSC_CORO_DETAIL_LOOP_TRACER_H

#include <cstddef>
#include <source_location>
#include <string_view>

#include "coro/time.h"

namespace coro::detail {

struct OffloadEvents;
struct PollEvents;

using TraceSink = void (*)(void* context, std::string_view message, const std::source_location& where) noexcept;

class LoopTracer {
public:
    LoopTracer() noexcept = default;

    void set_sink(TraceSink sink, void* context) noexcept {
        sink_ = sink;
        context_ = context;
    }

    [[nodiscard]] bool enabled() const noexcept { return sink_ != nullptr; }

    /// Build observer hook tables wired to this tracer for PollReactor and
    /// OffloadDispatcher without coupling those classes to LoopTracer or fmt.
    [[nodiscard]] PollEvents poll_events() noexcept;
    [[nodiscard]] OffloadEvents offload_events() noexcept;

    void run_started(std::source_location where = std::source_location::current()) const noexcept;
    void run_finished(std::source_location where = std::source_location::current()) const noexcept;
    void ready_drained(std::size_t resumed,
                       std::source_location where = std::source_location::current()) const noexcept;
    void inbox_batch(std::size_t count, std::source_location where = std::source_location::current()) const noexcept;
    void timer_armed(const void* timer, Duration remaining,
                     std::source_location where = std::source_location::current()) const noexcept;
    void timer_disarmed(const void* timer, std::source_location where = std::source_location::current()) const noexcept;
    void timer_fired(const void* timer, std::source_location where = std::source_location::current()) const noexcept;
    void fd_registered(int fd, short events,
                       std::source_location where = std::source_location::current()) const noexcept;
    void fd_unregistered(int fd, std::source_location where = std::source_location::current()) const noexcept;
    void poll_started(std::size_t fd_count, int timeout_ms,
                      std::source_location where = std::source_location::current()) const noexcept;
    void poll_recovered(unsigned failures, std::source_location where = std::source_location::current()) const noexcept;
    void poll_ready(int ready_count, std::source_location where = std::source_location::current()) const noexcept;
    void fd_ready(int fd, short revents, std::source_location where = std::source_location::current()) const noexcept;
    void poll_impaired(int error, unsigned failures,
                       std::source_location where = std::source_location::current()) const noexcept;
    void pool_created(unsigned workers, std::source_location where = std::source_location::current()) const noexcept;
    void offload_submitted(std::size_t queued,
                           std::source_location where = std::source_location::current()) const noexcept;

private:
    void emit(std::string_view message, const std::source_location& where) const noexcept;

    TraceSink sink_ = nullptr;
    void* context_ = nullptr;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_LOOP_TRACER_H
