// Coroutine runtime — internal fd registration node.
#ifndef YADDNSC_CORO_DETAIL_FD_ENTRY_H
#define YADDNSC_CORO_DETAIL_FD_ENTRY_H

#include <cassert>
#include <cstddef>
#include <exception>

namespace coro::detail {

class PollReactor;

/// One fd readiness registration, owned by its awaitable.
///
/// The registering object owns this node and keeps it alive until the wait
/// completes or is removed. Table bookkeeping fields are private to
/// PollReactor; destroying a linked entry terminates in Release (assert in Debug).
/// Thread safety: loop thread only.
class FdEntry {
public:
    FdEntry() noexcept = default;

    ~FdEntry() noexcept {
        assert(!linked_ && "fd entry destroyed while still registered in poll reactor");
        if (linked_) {
            std::terminate();
        }
    }

    FdEntry(const FdEntry&) = delete;
    FdEntry& operator=(const FdEntry&) = delete;
    FdEntry(FdEntry&&) = delete;
    FdEntry& operator=(FdEntry&&) = delete;

    [[nodiscard]] bool linked() const noexcept { return linked_; }

    int fd = -1;
    short events = 0;
    /// Dispatch target; runs on the loop thread and must not throw.
    void (*fn)(void*, short) noexcept = nullptr;
    void* context = nullptr;

private:
    friend class PollReactor;

    std::size_t index_ = 0;
    bool linked_ = false;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_FD_ENTRY_H
