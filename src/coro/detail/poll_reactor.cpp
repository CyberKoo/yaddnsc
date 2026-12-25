//
// Coroutine runtime — POSIX poll() reactor implementation.
//

#include "poll_reactor.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <ctime>  // timespec / nanosleep
#include <exception>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <sys/types.h>
#include <unistd.h>

#include "coro/detail/pipe.h"

namespace coro::detail {

namespace {

constexpr unsigned POLL_FAILURE_SHED_THRESHOLD = 8;
constexpr unsigned POLL_BACKOFF_SHIFT_MAX = 6;
constexpr long long POLL_BACKOFF_CAP_MS = 50;

}  // namespace

PollReactor::PollReactor(PollEvents events) : events_(events) {
    open_self_pipe();
}

PollReactor::~PollReactor() noexcept {
    close_self_pipe(std::source_location::current());
    assert(fds_.empty() && "poll reactor destroyed with registered file descriptors");
    if (!fds_.empty()) {
        std::terminate();
    }
}

void PollReactor::open_self_pipe() {
    auto [read_end, write_end] = make_pipe();
    if (!read_end || !write_end) {
        throw std::runtime_error("loop self-pipe creation failed");
    }
    pipe_read_ = std::move(read_end);
    pipe_write_ = std::move(write_end);
    pipe_entry_.fd = pipe_read_.get();
    pipe_entry_.events = POLLIN;
    pipe_entry_.fn = &PollReactor::on_pipe_ready;
    pipe_entry_.context = this;
    // Register directly without emitting an untraced open event so trace_sink
    // sees only user registrations and shutdown teardown consistently.
    fds_.push_back(&pipe_entry_);
    pollfds_scratch_.reserve(fds_.capacity());
    ready_entries_scratch_.reserve(fds_.capacity());
    pipe_entry_.index_ = fds_.size() - 1;
    pipe_entry_.linked_ = true;
    ++fds_revision_;
}

void PollReactor::shutdown(const std::source_location call_site) noexcept {
    close_self_pipe(call_site);
}

void PollReactor::close_self_pipe(const std::source_location& call_site) noexcept {
    const bool removed = remove_fd(pipe_entry_, call_site);
    static_cast<void>(removed);
    pipe_entry_.fd = -1;
    pipe_read_.reset();
    pipe_write_.reset();
}

void PollReactor::on_pipe_ready(void* context, short /*revents*/) noexcept {
    auto* self = static_cast<PollReactor*>(context);
    if (self->pipe_read_.get() < 0) {
        return;
    }
    char buffer[128];
    while (::read(self->pipe_read_.get(), buffer, sizeof(buffer)) > 0) {
    }
}

void PollReactor::wake() noexcept {
    if (pipe_write_.get() < 0) {
        return;
    }
    const char byte = 0;
    ssize_t written;
    do {
        written = ::write(pipe_write_.get(), &byte, 1);
    } while (written < 0 && errno == EINTR);
    if (written == 1 || (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
        return;
    }
    std::terminate();
}

void PollReactor::add_fd(FdEntry& entry, const std::source_location call_site) {
    assert(!entry.linked_ && "fd entry already registered");
    if (entry.linked_) {
        std::terminate();
    }
    fds_.push_back(&entry);
    try {
        pollfds_scratch_.reserve(fds_.capacity());
        ready_entries_scratch_.reserve(fds_.capacity());
    } catch (...) {
        fds_.pop_back();
        throw;
    }
    entry.index_ = fds_.size() - 1;
    entry.linked_ = true;
    ++fds_revision_;
    if (events_.on_fd_registered != nullptr) {
        events_.on_fd_registered(events_.context, entry.fd, entry.events, call_site);
    }
}

bool PollReactor::remove_fd(FdEntry& entry, const std::source_location call_site) noexcept {
    if (!entry.linked_) {
        return false;
    }
    entry.linked_ = false;
    for (ReadyEntry& pending : ready_entries_scratch_) {
        if (pending.registration == &entry) {
            pending = {};
        }
    }
    const std::size_t index = entry.index_;
    assert(index < fds_.size() && fds_[index] == &entry && "fd table/index desynchronized");
    FdEntry* moved = fds_.back();
    fds_[index] = moved;
    moved->index_ = index;
    fds_.pop_back();
    ++fds_revision_;
    if (events_.on_fd_unregistered != nullptr) {
        events_.on_fd_unregistered(events_.context, entry.fd, call_site);
    }
    return true;
}

void PollReactor::poll_once(int timeout_ms, const std::source_location call_site) {
    if (fds_.empty()) {
        return;
    }
    if (poll_revision_ != fds_revision_) {
        pollfds_scratch_.clear();
        for (const FdEntry* entry : fds_) {
            pollfds_scratch_.push_back(pollfd{entry->fd, entry->events, 0});
        }
        poll_revision_ = fds_revision_;
    }
    if (events_.on_poll_start != nullptr) {
        events_.on_poll_start(events_.context, pollfds_scratch_.size(), timeout_ms, call_site);
    }
    const int ready = ::poll(pollfds_scratch_.data(), static_cast<nfds_t>(pollfds_scratch_.size()), timeout_ms);
    if (ready < 0) {
        const int error = errno;
        if (error == EINTR) {
            return;
        }
        if (error != ENOMEM) {
            throw std::system_error(error, std::generic_category(), "loop poll");
        }
        on_poll_impaired(error, call_site);
        return;
    }
    if (poll_failures_ != 0) {
        if (events_.on_recovered != nullptr) {
            events_.on_recovered(events_.context, poll_failures_, call_site);
        }
        poll_failures_ = 0;
        poll_error_ = 0;
    }
    if (ready == 0) {
        return;
    }
    if (events_.on_ready != nullptr) {
        events_.on_ready(events_.context, ready, call_site);
    }

    ready_entries_scratch_.clear();
    for (std::size_t i = 0; i < fds_.size(); ++i) {
        if (pollfds_scratch_[i].revents != 0 && fds_[i]->fn != nullptr) {
            ready_entries_scratch_.push_back(
                ReadyEntry{fds_[i], fds_[i]->fn, fds_[i]->context, fds_[i]->fd, pollfds_scratch_[i].revents});
        }
    }
    // NOLINTNEXTLINE(modernize-loop-convert)  // reallocation hazard: not convertible to range-for
    for (std::size_t i = 0; i < ready_entries_scratch_.size(); ++i) {
        const ReadyEntry entry = ready_entries_scratch_[i];
        if (entry.fn != nullptr) {
            if (events_.on_fd_ready != nullptr) {
                events_.on_fd_ready(events_.context, entry.fd, entry.revents, call_site);
            }
            entry.fn(entry.context, entry.revents);
        }
    }
    ready_entries_scratch_.clear();
}

void PollReactor::on_poll_impaired(const int error, const std::source_location& call_site) noexcept {
    ++poll_failures_;
    poll_error_ = error;
    if (events_.on_impaired != nullptr) {
        events_.on_impaired(events_.context, error, poll_failures_, call_site);
    }
    if (poll_failures_ >= POLL_FAILURE_SHED_THRESHOLD) {
        ready_entries_scratch_.clear();
        for (const FdEntry* entry : fds_) {
            if (entry->fn != nullptr) {
                ready_entries_scratch_.push_back(ReadyEntry{entry, entry->fn, entry->context, entry->fd, POLLERR});
            }
        }
        // NOLINTNEXTLINE(modernize-loop-convert)  // reallocation hazard: not convertible to range-for
        for (std::size_t i = 0; i < ready_entries_scratch_.size(); ++i) {
            const ReadyEntry entry = ready_entries_scratch_[i];
            if (entry.fn != nullptr) {
                entry.fn(entry.context, entry.revents);
            }
        }
        ready_entries_scratch_.clear();
    }
    const unsigned shift = std::min(poll_failures_ - 1, POLL_BACKOFF_SHIFT_MAX);
    const auto millis = std::min(1LL << shift, POLL_BACKOFF_CAP_MS);
    const timespec duration{.tv_sec = millis / 1000, .tv_nsec = (millis % 1000) * 1'000'000};
    ::nanosleep(&duration, nullptr);
}

}  // namespace coro::detail
