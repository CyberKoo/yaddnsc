//
// http/detail — synchronized key/LRU/expiry indexes for ConnectionPool.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOL_ENTRY_INDEX_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOL_ENTRY_INDEX_H

#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>

#include "coro/time.h"
#include "infrastructure/http/detail/pool_key.h"

namespace http::detail {

class PooledConnection;
class PoolEntryIndex;

enum class PoolEntryState : std::uint8_t {
    IDLE,     ///< Parked in `lru_idle_`, its key bucket's `idle` list, and optionally `expiry_index_`.
    ACTIVE,   ///< Registered in its key bucket's `active` list with at least one active lease.
    RETIRED,  ///< Removed from all pool indexes; permanently non-reusable.
};

/// One pooled connection slot tracked across PoolEntryIndex and active leases.
class PoolEntry final {
public:
    PoolEntry(PoolKey key, std::shared_ptr<PooledConnection> conn) noexcept;

    [[nodiscard]] const PoolKey& key() const noexcept { return key_; }
    [[nodiscard]] PooledConnection& conn() const noexcept { return *conn_; }
    [[nodiscard]] std::size_t lease_count() const noexcept { return lease_count_; }

    /// Increment active lease count; returns true when transitioning 0 -> 1.
    [[nodiscard]] bool acquire_lease_ref() noexcept { return (++lease_count_) == 1U; }

    /// Decrement active lease count; returns true when transitioning 1 -> 0.
    [[nodiscard]] bool release_lease_ref() noexcept;

private:
    friend class PoolEntryIndex;

    PoolKey key_;
    std::shared_ptr<PooledConnection> conn_;
    std::size_t lease_count_{0};
    PoolEntryState state_{PoolEntryState::RETIRED};
    std::list<std::shared_ptr<PoolEntry>>::iterator lru_it_{};
    std::list<std::shared_ptr<PoolEntry>>::iterator bucket_it_{};
    std::optional<std::multimap<coro::TimePoint, std::shared_ptr<PoolEntry>>::iterator> expiry_it_{};
};

/// Owns and maintains the three synchronized pool indexes (`by_key_`,
/// `lru_idle_`, and `expiry_index_`). Prefers active multiplexed entries with
/// remaining stream capacity before falling back to idle entries.
class PoolEntryIndex final {
public:
    void register_active(const std::shared_ptr<PoolEntry>& entry);

    [[nodiscard]] std::shared_ptr<PoolEntry> checkout(const PoolKey& key, coro::TimePoint now) noexcept;

    /// Transition an entry with zero remaining leases from ACTIVE to IDLE.
    void return_to_idle(const std::shared_ptr<PoolEntry>& entry, std::size_t max_idle) noexcept;

    void retire(const std::shared_ptr<PoolEntry>& entry) noexcept;
    void sweep_expired(coro::TimePoint now) noexcept;
    void clear_all() noexcept;

    [[nodiscard]] bool is_active(const PoolEntry& entry) const noexcept { return entry.state_ == PoolEntryState::ACTIVE; }
    [[nodiscard]] std::size_t idle_count() const noexcept { return lru_idle_.size(); }

private:
    struct KeyBucket {
        std::list<std::shared_ptr<PoolEntry>> idle;    ///< Front = most recently used idle entry for this key.
        std::list<std::shared_ptr<PoolEntry>> active;  ///< Checked-out or freshly registered entries for this key.

        [[nodiscard]] bool empty() const noexcept { return idle.empty() && active.empty(); }
    };

    void unlink_from_idle_indexes(PoolEntry& entry) noexcept;
    void unlink_entry(KeyBucket& bucket, PoolEntry& entry) noexcept;
    void mark_active(KeyBucket& bucket, PoolEntry& entry) noexcept;
    [[nodiscard]] std::shared_ptr<PoolEntry> pick_multiplexed_active(KeyBucket& bucket) const noexcept;
    [[nodiscard]] std::shared_ptr<PoolEntry> pick_idle(KeyBucket& bucket, coro::TimePoint now) noexcept;
    void evict_over_limit(std::size_t max_idle) noexcept;

    std::unordered_map<PoolKey, KeyBucket, PoolKeyHash> by_key_;
    /// Front = most recently used idle entry; back = eviction candidate.
    std::list<std::shared_ptr<PoolEntry>> lru_idle_;
    /// Idle entries with bounded keep-alive / idle TTL, ordered by earliest expiry.
    std::multimap<coro::TimePoint, std::shared_ptr<PoolEntry>> expiry_index_;
};

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_POOL_ENTRY_INDEX_H
