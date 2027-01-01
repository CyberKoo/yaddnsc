#include "infrastructure/http/detail/pool_entry_index.h"

#include <cassert>
#include <iterator>
#include <ranges>
#include <utility>

#include "infrastructure/http/detail/pooled_connection.h"

namespace http::detail {

PoolEntry::PoolEntry(PoolKey key, std::shared_ptr<PooledConnection> conn) noexcept
    : key_(std::move(key)), conn_(std::move(conn)) {}

bool PoolEntry::release_lease_ref() noexcept {
    assert(lease_count_ > 0);
    return (--lease_count_) == 0U;
}

void PoolEntryIndex::register_active(const std::shared_ptr<PoolEntry>& entry) {
    const auto [it, inserted] = by_key_.try_emplace(entry->key_);
    try {
        entry->bucket_it_ = it->second.active.insert(it->second.active.end(), entry);
    } catch (...) {
        if (inserted) {
            by_key_.erase(it);
        }
        throw;
    }
    entry->state_ = PoolEntryState::ACTIVE;
}

std::shared_ptr<PoolEntry> PoolEntryIndex::checkout(const PoolKey& key, const coro::TimePoint now) noexcept {
    const auto it = by_key_.find(key);
    if (it == by_key_.end()) {
        return nullptr;
    }
    auto& bucket = it->second;

    if (auto mux = pick_multiplexed_active(bucket); mux != nullptr) {
        return mux;
    }
    if (auto selected = pick_idle(bucket, now); selected != nullptr) {
        mark_active(bucket, *selected);
        return selected;
    }
    if (bucket.empty()) {
        by_key_.erase(it);
    }
    return nullptr;
}

void PoolEntryIndex::return_to_idle(const std::shared_ptr<PoolEntry>& entry, const std::size_t max_idle) noexcept {
    assert(entry->state_ == PoolEntryState::ACTIVE);
    assert(entry->lease_count_ == 0);
    const auto it = by_key_.find(entry->key_);
    assert(it != by_key_.end());
    bool pushed_lru = false;
    try {
        lru_idle_.push_front(entry);
        pushed_lru = true;
        entry->lru_it_ = lru_idle_.begin();
        if (const auto deadline = entry->conn_->idle_deadline(); deadline.has_value()) {
            entry->expiry_it_ = expiry_index_.emplace(*deadline, entry);
        }
    } catch (...) {
        if (pushed_lru) {
            lru_idle_.pop_front();
        }
        entry->expiry_it_.reset();
        retire(entry);
        return;
    }
    it->second.idle.splice(it->second.idle.begin(), it->second.active, entry->bucket_it_);
    entry->state_ = PoolEntryState::IDLE;
    evict_over_limit(max_idle);
}

void PoolEntryIndex::retire(const std::shared_ptr<PoolEntry>& entry) noexcept {
    if (entry->state_ == PoolEntryState::RETIRED) {
        entry->conn_->close();
        return;
    }
    if (const auto it = by_key_.find(entry->key_); it != by_key_.end()) {
        unlink_entry(it->second, *entry);
        if (it->second.empty()) {
            by_key_.erase(it);
        }
    } else {
        entry->state_ = PoolEntryState::RETIRED;
    }
    entry->conn_->close();
}

void PoolEntryIndex::sweep_expired(const coro::TimePoint now) noexcept {
    while (!expiry_index_.empty() && now >= expiry_index_.begin()->first) {
        const auto entry = expiry_index_.begin()->second;
        retire(entry);
    }
}

void PoolEntryIndex::clear_all() noexcept {
    expiry_index_.clear();
    std::unordered_map<PoolKey, KeyBucket, PoolKeyHash> buckets;
    buckets.swap(by_key_);
    std::list<std::shared_ptr<PoolEntry>> idle;
    idle.swap(lru_idle_);
    const auto retire_list = [](const std::list<std::shared_ptr<PoolEntry>>& entries) noexcept {
        for (const auto& entry : entries) {
            entry->state_ = PoolEntryState::RETIRED;
            entry->expiry_it_.reset();
            entry->conn_->close();
        }
    };
    for (const auto& bucket : buckets | std::views::values) {
        retire_list(bucket.idle);
        retire_list(bucket.active);
    }
}

void PoolEntryIndex::unlink_from_idle_indexes(PoolEntry& entry) noexcept {
    lru_idle_.erase(entry.lru_it_);
    if (entry.expiry_it_.has_value()) {
        expiry_index_.erase(*entry.expiry_it_);
        entry.expiry_it_.reset();
    }
}

void PoolEntryIndex::unlink_entry(KeyBucket& bucket, PoolEntry& entry) noexcept {
    assert(entry.state_ != PoolEntryState::RETIRED);
    if (entry.state_ == PoolEntryState::IDLE) {
        unlink_from_idle_indexes(entry);
        bucket.idle.erase(entry.bucket_it_);
    } else {
        bucket.active.erase(entry.bucket_it_);
    }
    entry.state_ = PoolEntryState::RETIRED;
}

void PoolEntryIndex::mark_active(KeyBucket& bucket, PoolEntry& entry) noexcept {
    assert(entry.state_ == PoolEntryState::IDLE);
    unlink_from_idle_indexes(entry);
    bucket.active.splice(bucket.active.end(), bucket.idle, entry.bucket_it_);
    entry.state_ = PoolEntryState::ACTIVE;
}

std::shared_ptr<PoolEntry> PoolEntryIndex::pick_multiplexed_active(KeyBucket& bucket) const noexcept {
    for (const auto& candidate : bucket.active) {
        if (candidate->conn_->is_multiplexed() && candidate->conn_->can_accept_exchange()) {
            return candidate;
        }
    }
    return nullptr;
}

std::shared_ptr<PoolEntry> PoolEntryIndex::pick_idle(KeyBucket& bucket, const coro::TimePoint now) noexcept {
    for (auto cur = bucket.idle.begin(); cur != bucket.idle.end();) {
        const auto next = std::next(cur);
        std::shared_ptr<PoolEntry> candidate = *cur;
        if (candidate->conn_->can_accept_exchange() && !candidate->conn_->expired(now)) {
            return candidate;
        }
        unlink_entry(bucket, *candidate);
        candidate->conn_->close();
        cur = next;
    }
    return nullptr;
}

void PoolEntryIndex::evict_over_limit(const std::size_t max_idle) noexcept {
    while (lru_idle_.size() > max_idle) {
        const auto evicted = lru_idle_.back();
        retire(evicted);
    }
}

}  // namespace http::detail
