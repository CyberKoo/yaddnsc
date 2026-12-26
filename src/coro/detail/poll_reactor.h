//
// Coroutine runtime — POSIX poll() reactor, self-pipe wakeup, and ENOMEM
// load-shedding/backoff state.
//

#ifndef YADDNSC_CORO_DETAIL_POLL_REACTOR_H
#define YADDNSC_CORO_DETAIL_POLL_REACTOR_H

#include <cstddef>
#include <cstdint>
#include <source_location>
#include <vector>

#include <poll.h>

#include "coro/detail/fd_entry.h"
#include "support/platform/fd.hpp"

namespace coro::detail {

/// Optional poll observer hooks (null by default). Keeps PollReactor free of
/// formatting and diagnostic dependencies while keeping poll_once() cohesive.
struct PollEvents {
    void* context = nullptr;
    void (*on_fd_registered)(void*, int fd, short events, const std::source_location&) noexcept = nullptr;
    void (*on_fd_unregistered)(void*, int fd, const std::source_location&) noexcept = nullptr;
    void (*on_poll_start)(void*, std::size_t fd_count, int timeout_ms, const std::source_location&) noexcept = nullptr;
    void (*on_recovered)(void*, unsigned failures, const std::source_location&) noexcept = nullptr;
    void (*on_ready)(void*, int ready_count, const std::source_location&) noexcept = nullptr;
    void (*on_fd_ready)(void*, int fd, short revents, const std::source_location&) noexcept = nullptr;
    void (*on_impaired)(void*, int error, unsigned failures, const std::source_location&) noexcept = nullptr;
};

/// Encapsulated POSIX poll() reactor owning the fd table, scratch buffers,
/// self-pipe, and poll() impairment state. Kept behind a forward declaration
/// in Loop so <poll.h> does not leak through loop.h or loop.cpp.
class PollReactor {
public:
    explicit PollReactor(PollEvents events = {});
    ~PollReactor() noexcept;

    PollReactor(const PollReactor&) = delete;
    PollReactor& operator=(const PollReactor&) = delete;

    void add_fd(FdEntry& entry, std::source_location call_site = std::source_location::current());
    [[nodiscard]] bool remove_fd(FdEntry& entry,
                                 std::source_location call_site = std::source_location::current()) noexcept;

    /// Close the internal wake pipe during loop teardown; attributes the trace
    /// event to @p call_site.
    void shutdown(std::source_location call_site = std::source_location::current()) noexcept;

    /// Run one complete poll round: rebuild dirty pollfds, call ::poll(),
    /// handle EINTR/ENOMEM shedding + backoff, and dispatch ready callbacks.
    void poll_once(int timeout_ms, std::source_location call_site = std::source_location::current());
    void wake() noexcept;

    [[nodiscard]] bool empty() const noexcept { return fds_.empty(); }

    [[nodiscard]] bool has_user_fds() const noexcept { return fds_.size() > 1; }

    [[nodiscard]] bool table_changed() const noexcept { return poll_revision_ != fds_revision_; }

    [[nodiscard]] int poll_error() const noexcept { return poll_error_; }

private:
    struct ReadyEntry {
        const FdEntry* registration = nullptr;
        void (*fn)(void*, short) noexcept = nullptr;
        void* context = nullptr;
        int fd = -1;
        short revents = 0;
    };

    void open_self_pipe();
    void close_self_pipe(const std::source_location& call_site) noexcept;
    static void on_pipe_ready(void* context, short revents) noexcept;
    void on_poll_impaired(int error, const std::source_location& call_site) noexcept;

    PollEvents events_{};
    std::vector<FdEntry*> fds_;
    std::uint64_t fds_revision_ = 0;
    std::uint64_t poll_revision_ = 0;
    std::vector<pollfd> pollfds_scratch_;
    std::vector<ReadyEntry> ready_entries_scratch_;
    FdEntry pipe_entry_{};
    support::UniqueFd pipe_read_;
    support::UniqueFd pipe_write_;
    int poll_error_ = 0;
    unsigned poll_failures_ = 0;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_POLL_REACTOR_H
