//
// Coroutine runtime — offload worker pool and admission queue implementation.
//

#include "offload_dispatcher.h"

#include <algorithm>
#include <cassert>
#include <exception>
#include <stdexcept>
#include <thread>
#include <utility>

#include "coro/detail/offload_admission.h"

#include "BS_thread_pool.hpp"

namespace coro::detail {

namespace {

constexpr unsigned OFFLOAD_MIN_WORKERS = 2;
constexpr unsigned OFFLOAD_WORKER_LIMIT = 4;

}  // namespace

// Defined before constructors/destructors so libc++ sees a complete Pool type
// when instantiating ~unique_ptr<Pool>.
class OffloadDispatcher::Pool {
public:
    explicit Pool(unsigned workers) : pool_(workers) {}

    template<typename F>
    void submit(F&& job) {
        pool_.detach_task(std::forward<F>(job));
    }

    [[nodiscard]] unsigned workers() const { return static_cast<unsigned>(pool_.get_thread_count()); }

    [[nodiscard]] std::size_t queued() const { return pool_.get_tasks_queued(); }

private:
    BS::thread_pool<> pool_;
};

OffloadDispatcher::OffloadDispatcher(WakeFn wake, void* wake_context, OffloadEvents events) noexcept
    : wake_(wake), wake_context_(wake_context), events_(events) {}

OffloadDispatcher::~OffloadDispatcher() noexcept {
    join();
}

unsigned OffloadDispatcher::default_workers() noexcept {
    return std::max(OFFLOAD_MIN_WORKERS, std::min(std::thread::hardware_concurrency(), OFFLOAD_WORKER_LIMIT));
}

unsigned OffloadDispatcher::workers() const noexcept {
    return pool_ ? pool_->workers() : pool_workers_;
}

void OffloadDispatcher::set_workers(unsigned workers) noexcept {
    assert(pool_ == nullptr && "worker count must be set before the first offload");
    if (pool_ != nullptr) {
        std::terminate();
    }
    pool_workers_ = std::max(1U, workers);
}

void OffloadDispatcher::ensure_pool(const std::source_location& call_site) {
    if (!pool_) {
        pool_ = std::make_unique<Pool>(pool_workers_);
        if (events_.on_pool_created != nullptr) {
            events_.on_pool_created(events_.context, pool_->workers(), call_site);
        }
    }
}

void OffloadDispatcher::cancel(OffloadAdmission& admission) noexcept {
    admission.hook.unlink();
    admission.run = nullptr;
    if (auto release = std::exchange(admission.release, nullptr); release != nullptr) {
        release(admission.owner);
    }
}

void OffloadDispatcher::admit(OffloadAdmission& admission, const std::source_location call_site) {
    if (admission.run == nullptr || admission.failed == nullptr) {
        throw std::logic_error("offload admission requires a job and failure completion");
    }
    ensure_pool(call_site);
    const unsigned capacity = pool_->workers();
    if (pending_ < capacity && queue_.empty()) {
        auto fn = std::exchange(admission.run, nullptr);
        auto release = std::exchange(admission.release, nullptr);
        try {
            submit(fn, admission.owner, call_site);
        } catch (...) {
            if (release != nullptr) {
                release(admission.owner);
            }
            throw;
        }
        admission.submitted = true;
        return;
    }
    queue_.push_back(admission.hook);
}

void OffloadDispatcher::dispatch(const std::source_location call_site) noexcept {
    assert(pool_ != nullptr && "dispatch requires an initialized offload pool");
    if (!pool_) {
        std::terminate();
    }
    while (!queue_.empty() && pending_ < pool_->workers()) {
        auto& admission = *queue_.pop_front();
        auto fn = std::exchange(admission.run, nullptr);
        auto release = std::exchange(admission.release, nullptr);
        try {
            submit(fn, admission.owner, call_site);
            admission.submitted = true;
        } catch (...) {
            if (release != nullptr) {
                release(admission.owner);
            }
            admission.failed(admission.owner, std::current_exception());
        }
    }
}

void OffloadDispatcher::submit(void (*fn)(void*) noexcept, void* owner, const std::source_location& call_site) {
    ensure_pool(call_site);
    pending_.fetch_add(1, std::memory_order_relaxed);
    try {
        pool_->submit([this, fn, owner]() noexcept {
            fn(owner);
            pending_.fetch_sub(1, std::memory_order_release);
            wake_(wake_context_);
        });
    } catch (...) {
        pending_.fetch_sub(1, std::memory_order_relaxed);
        throw;
    }
    if (events_.on_submitted != nullptr) {
        events_.on_submitted(events_.context, pool_->queued(), call_site);
    }
}

void OffloadDispatcher::join() noexcept {
    pool_.reset();
}

}  // namespace coro::detail
