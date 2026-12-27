//
// Coroutine runtime — centralized loop trace formatter implementation.
//

#include "loop_tracer.h"

#include <chrono>
#include <cstring>  // IWYU pragma: keep — clang resolves std::strerror transitively, GCC does not
#include <string>

#include <poll.h>
#include <yaddnsc/util/format.hpp>

#include "coro/detail/offload_dispatcher.h"
#include "coro/detail/poll_reactor.h"
#include "support/fmt.hpp"

namespace coro::detail {
namespace {

[[nodiscard]] std::string describe_poll_events(short events) {
    std::string out;
    const auto append = [&out](const char* name) {
        if (!out.empty()) {
            out += '|';
        }
        out += name;
    };
    if ((events & POLLIN) != 0) {
        append("POLLIN");
    }
    if ((events & POLLOUT) != 0) {
        append("POLLOUT");
    }
    if ((events & POLLPRI) != 0) {
        append("POLLPRI");
    }
    if ((events & POLLERR) != 0) {
        append("POLLERR");
    }
    if ((events & POLLHUP) != 0) {
        append("POLLHUP");
    }
    if ((events & POLLNVAL) != 0) {
        append("POLLNVAL");
    }
    if (out.empty()) {
        out = "0";
    }
    return out;
}

}  // namespace

void LoopTracer::emit(std::string_view message, const std::source_location& where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    sink_(context_, message, where);
}

PollEvents LoopTracer::poll_events() noexcept {
    return PollEvents{
        .context = this,
        .on_fd_registered =
            [](void* ctx, int fd, short events, const std::source_location& where) noexcept {
                static_cast<const LoopTracer*>(ctx)->fd_registered(fd, events, where);
            },
        .on_fd_unregistered =
            [](void* ctx, int fd, const std::source_location& where) noexcept {
                static_cast<const LoopTracer*>(ctx)->fd_unregistered(fd, where);
            },
        .on_poll_start =
            [](void* ctx, std::size_t fd_count, int timeout_ms, const std::source_location& where) noexcept {
                static_cast<const LoopTracer*>(ctx)->poll_started(fd_count, timeout_ms, where);
            },
        .on_recovered =
            [](void* ctx, unsigned failures, const std::source_location& where) noexcept {
                static_cast<const LoopTracer*>(ctx)->poll_recovered(failures, where);
            },
        .on_ready =
            [](void* ctx, int ready_count, const std::source_location& where) noexcept {
                static_cast<const LoopTracer*>(ctx)->poll_ready(ready_count, where);
            },
        .on_fd_ready =
            [](void* ctx, int fd, short revents, const std::source_location& where) noexcept {
                static_cast<const LoopTracer*>(ctx)->fd_ready(fd, revents, where);
            },
        .on_impaired =
            [](void* ctx, int error, unsigned failures, const std::source_location& where) noexcept {
                static_cast<const LoopTracer*>(ctx)->poll_impaired(error, failures, where);
            },
    };
}

OffloadEvents LoopTracer::offload_events() noexcept {
    return OffloadEvents{
        .context = this,
        .on_pool_created =
            [](void* ctx, unsigned workers, const std::source_location& where) noexcept {
                static_cast<const LoopTracer*>(ctx)->pool_created(workers, where);
            },
        .on_submitted =
            [](void* ctx, std::size_t queued, const std::source_location& where) noexcept {
                static_cast<const LoopTracer*>(ctx)->offload_submitted(queued, where);
            },
    };
}

void LoopTracer::run_started(const std::source_location where) const noexcept {
    if (sink_ != nullptr) {
        emit("run() starting", where);
    }
}

void LoopTracer::run_finished(const std::source_location where) const noexcept {
    if (sink_ != nullptr) {
        emit("run() returning, session complete", where);
    }
}

void LoopTracer::ready_drained(const std::size_t resumed, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("Drained ready queue, resumed {} frame(s)", resumed), where);
    } catch (...) {
    }
}

void LoopTracer::inbox_batch(const std::size_t count, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("Processing {} inbox callback(s)", count), where);
    } catch (...) {
    }
}

void LoopTracer::timer_armed(const void* timer, const Duration remaining,
                             const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
        emit(fmt::format("Armed timer {} (fires in {} ms)", timer, ms), where);
    } catch (...) {
    }
}

void LoopTracer::timer_disarmed(const void* timer, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("Disarmed timer {}", timer), where);
    } catch (...) {
    }
}

void LoopTracer::timer_fired(const void* timer, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("Firing timer {}", timer), where);
    } catch (...) {
    }
}

void LoopTracer::fd_registered(const int fd, const short events, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("Registered fd {} for events {}", fd, describe_poll_events(events)), where);
    } catch (...) {
    }
}

void LoopTracer::fd_unregistered(const int fd, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("Unregistered fd {}", fd), where);
    } catch (...) {
    }
}

void LoopTracer::poll_started(const std::size_t fd_count, const int timeout_ms,
                              const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("poll() on {} fd(s), timeout {} ms", fd_count, timeout_ms), where);
    } catch (...) {
    }
}

void LoopTracer::poll_recovered(const unsigned failures, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("poll() recovered after {} consecutive failure(s)", failures), where);
    } catch (...) {
    }
}

void LoopTracer::poll_ready(const int ready_count, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("poll() reported {} ready fd(s)", ready_count), where);
    } catch (...) {
    }
}

void LoopTracer::fd_ready(const int fd, const short revents, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("Fd {} ready: {}", fd, describe_poll_events(revents)), where);
    } catch (...) {
    }
}

void LoopTracer::poll_impaired(const int error, const unsigned failures,
                               const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("poll() impaired: {} (consecutive failure {})", std::strerror(error), failures), where);
    } catch (...) {
    }
}

void LoopTracer::pool_created(const unsigned workers, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("Created offload pool with {} worker(s)", workers), where);
    } catch (...) {
    }
}

void LoopTracer::offload_submitted(const std::size_t queued, const std::source_location where) const noexcept {
    if (sink_ == nullptr) {
        return;
    }
    try {
        emit(fmt::format("Submitted offload job, {} now queued", queued), where);
    } catch (...) {
    }
}

}  // namespace coro::detail
