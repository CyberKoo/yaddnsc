//
// Coroutine runtime — offload worker pool and admission queue.
//

#ifndef YADDNSC_CORO_DETAIL_OFFLOAD_DISPATCHER_H
#define YADDNSC_CORO_DETAIL_OFFLOAD_DISPATCHER_H

#include <atomic>
#include <cstddef>
#include <memory>
#include <source_location>

#include "coro/detail/intrusive_list.hpp"

namespace coro::detail {

struct OffloadAdmission;

/// Optional lifecycle observer hooks (null by default). Keeps OffloadDispatcher
/// free of formatting and diagnostic dependencies.
struct OffloadEvents {
    void* context = nullptr;
    void (*on_pool_created)(void*, unsigned workers, const std::source_location&) noexcept = nullptr;
    void (*on_submitted)(void*, std::size_t queued, const std::source_location&) noexcept = nullptr;
};

/// Lazily-created worker pool and FIFO admission queue.
/// All methods except worker completion decrement are loop-thread only.
class OffloadDispatcher {
public:
    using WakeFn = void (*)(void*) noexcept;

    OffloadDispatcher(WakeFn wake, void* wake_context, OffloadEvents events = {}) noexcept;
    ~OffloadDispatcher() noexcept;

    OffloadDispatcher(const OffloadDispatcher&) = delete;
    OffloadDispatcher& operator=(const OffloadDispatcher&) = delete;

    [[nodiscard]] static unsigned default_workers() noexcept;
    [[nodiscard]] unsigned workers() const noexcept;
    void set_workers(unsigned workers) noexcept;

    void admit(OffloadAdmission& admission, std::source_location call_site = std::source_location::current());
    void cancel(OffloadAdmission& admission) noexcept;
    void dispatch(std::source_location call_site = std::source_location::current()) noexcept;

    /// Join all submitted workers before the loop destroys its inbox and wake pipe.
    void join() noexcept;

    [[nodiscard]] bool queue_empty() const noexcept { return queue_.empty(); }

    [[nodiscard]] bool idle() const noexcept { return queue_.empty() && pending_.load(std::memory_order_acquire) == 0; }

private:
    class Pool;

    void ensure_pool(const std::source_location& call_site);
    void submit(void (*fn)(void*) noexcept, void* owner, const std::source_location& call_site);

    WakeFn wake_ = nullptr;
    void* wake_context_ = nullptr;
    OffloadEvents events_{};
    std::unique_ptr<Pool> pool_;
    unsigned pool_workers_ = default_workers();
    std::atomic<std::size_t> pending_{0};
    IntrusiveList<OffloadAdmission> queue_;
};

}  // namespace coro::detail

#endif  // YADDNSC_CORO_DETAIL_OFFLOAD_DISPATCHER_H
