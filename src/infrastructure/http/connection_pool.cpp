//
// http — independent, loop-local LRU connection pool shared across HTTP exchanges.
//

#include "connection_pool.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <exception>
#include <expected>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <utility>

#include <spdlog/spdlog.h>

#include "coro/now.hpp"
#include "coro/task.hpp"
#include "coro/time.h"
#include "infrastructure/http/detail/h1_connection.h"
#include "infrastructure/http/detail/hop_exchange.h"
#include "infrastructure/http/detail/pool_key.h"
#include "infrastructure/http/detail/pooled_connection.h"
#include "infrastructure/http/detail/retry_policy.h"
#include "infrastructure/http/detail/transport.h"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/types.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/http/types.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/transport/stream.h"
#include "support/redact.hpp"

namespace http {
namespace {

enum class EntryState : std::uint8_t {
    IDLE,     ///< Parked in `lru_idle_`, its key bucket's `idle` list, and optionally `expiry_index_`.
    ACTIVE,   ///< Registered in its key bucket's `active` list with at least one active lease.
    RETIRED,  ///< Removed from all pool indexes; permanently non-reusable.
};

class EntryIndex;

class Entry {
public:
    Entry(detail::PoolKey key, std::shared_ptr<detail::PooledConnection> conn) noexcept
        : key_(std::move(key)), conn_(std::move(conn)) {}

    [[nodiscard]] const detail::PoolKey& key() const noexcept { return key_; }

    [[nodiscard]] detail::PooledConnection& conn() const noexcept { return *conn_; }

private:
    friend class EntryIndex;

    detail::PoolKey key_;
    std::shared_ptr<detail::PooledConnection> conn_;
    EntryState state_{EntryState::RETIRED};
    std::list<std::shared_ptr<Entry>>::iterator lru_it_{};
    std::list<std::shared_ptr<Entry>>::iterator bucket_it_{};
    std::optional<std::multimap<coro::TimePoint, std::shared_ptr<Entry>>::iterator> expiry_it_{};
};

/// Owns and maintains the three synchronized pool indexes (`by_key_`,
/// `lru_idle_`, and `expiry_index_`) so no external caller mutates entry state
/// or list iterators directly.
class EntryIndex {
public:
    void register_active(const std::shared_ptr<Entry>& entry) {
        const auto [it, inserted] = by_key_.try_emplace(entry->key_);
        try {
            entry->bucket_it_ = it->second.active.insert(it->second.active.end(), entry);
        } catch (...) {
            if (inserted) {
                by_key_.erase(it);
            }
            throw;
        }
        entry->state_ = EntryState::ACTIVE;
    }

    [[nodiscard]] std::shared_ptr<Entry> checkout(const detail::PoolKey& key, const coro::TimePoint now) noexcept {
        const auto it = by_key_.find(key);
        if (it == by_key_.end()) {
            return nullptr;
        }
        auto& bucket = it->second;

        if (auto selected = pick_idle(bucket, now); selected != nullptr) {
            mark_active(bucket, *selected);
            return selected;
        }
        if (bucket.empty()) {
            by_key_.erase(it);
        }
        return nullptr;
    }

    void return_to_idle(const std::shared_ptr<Entry>& entry, const std::size_t max_idle) noexcept {
        assert(entry->state_ == EntryState::ACTIVE);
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
        entry->state_ = EntryState::IDLE;
        evict_over_limit(max_idle);
    }

    void retire(const std::shared_ptr<Entry>& entry) noexcept {
        if (entry->state_ == EntryState::RETIRED) {
            entry->conn_->close();
            return;
        }
        if (const auto it = by_key_.find(entry->key_); it != by_key_.end()) {
            unlink_entry(it->second, *entry);
            if (it->second.empty()) {
                by_key_.erase(it);
            }
        } else {
            entry->state_ = EntryState::RETIRED;
        }
        entry->conn_->close();
    }

    void sweep_expired(const coro::TimePoint now) noexcept {
        while (!expiry_index_.empty() && now >= expiry_index_.begin()->first) {
            const auto entry = expiry_index_.begin()->second;
            retire(entry);
        }
    }

    void clear_all() noexcept {
        expiry_index_.clear();
        std::unordered_map<detail::PoolKey, KeyBucket, detail::PoolKeyHash> buckets;
        buckets.swap(by_key_);
        std::list<std::shared_ptr<Entry>> idle;
        idle.swap(lru_idle_);
        const auto retire_list = [](const std::list<std::shared_ptr<Entry>>& entries) noexcept {
            for (const auto& entry : entries) {
                entry->state_ = EntryState::RETIRED;
                entry->expiry_it_.reset();
                entry->conn_->close();
            }
        };
        for (const auto& bucket : buckets | std::views::values) {
            retire_list(bucket.idle);
            retire_list(bucket.active);
        }
    }

    [[nodiscard]] bool is_active(const Entry& entry) const noexcept { return entry.state_ == EntryState::ACTIVE; }

    [[nodiscard]] std::size_t idle_count() const noexcept { return lru_idle_.size(); }

private:
    struct KeyBucket {
        std::list<std::shared_ptr<Entry>> idle;    ///< Front = most recently used idle entry for this key.
        std::list<std::shared_ptr<Entry>> active;  ///< Checked-out or freshly registered entries for this key.

        [[nodiscard]] bool empty() const noexcept { return idle.empty() && active.empty(); }
    };

    void unlink_from_idle_indexes(Entry& entry) noexcept {
        lru_idle_.erase(entry.lru_it_);
        if (entry.expiry_it_.has_value()) {
            expiry_index_.erase(*entry.expiry_it_);
            entry.expiry_it_.reset();
        }
    }

    void unlink_entry(KeyBucket& bucket, Entry& entry) noexcept {
        assert(entry.state_ != EntryState::RETIRED);
        if (entry.state_ == EntryState::IDLE) {
            unlink_from_idle_indexes(entry);
            bucket.idle.erase(entry.bucket_it_);
        } else {
            bucket.active.erase(entry.bucket_it_);
        }
        entry.state_ = EntryState::RETIRED;
    }

    void mark_active(KeyBucket& bucket, Entry& entry) noexcept {
        assert(entry.state_ == EntryState::IDLE);
        unlink_from_idle_indexes(entry);
        bucket.active.splice(bucket.active.end(), bucket.idle, entry.bucket_it_);
        entry.state_ = EntryState::ACTIVE;
    }

    [[nodiscard]] std::shared_ptr<Entry> pick_idle(KeyBucket& bucket, const coro::TimePoint now) noexcept {
        for (auto cur = bucket.idle.begin(); cur != bucket.idle.end();) {
            const auto next = std::next(cur);
            std::shared_ptr<Entry> candidate = *cur;
            if (candidate->conn_->can_accept_exchange() && !candidate->conn_->expired(now)) {
                return candidate;
            }
            unlink_entry(bucket, *candidate);
            candidate->conn_->close();
            cur = next;
        }
        return nullptr;
    }

    void evict_over_limit(const std::size_t max_idle) noexcept {
        while (lru_idle_.size() > max_idle) {
            const auto evicted = lru_idle_.back();
            retire(evicted);
        }
    }

    std::unordered_map<detail::PoolKey, KeyBucket, detail::PoolKeyHash> by_key_;
    /// Front = most recently used idle entry; back = eviction candidate.
    std::list<std::shared_ptr<Entry>> lru_idle_;
    /// Idle entries with bounded keep-alive / idle TTL, ordered by earliest expiry.
    std::multimap<coro::TimePoint, std::shared_ptr<Entry>> expiry_index_;
};

[[nodiscard]] detail::PoolKey make_key(const Origin& origin, const Options& options) {
    return detail::PoolKey{
        .scheme = origin.scheme,
        .host = origin.host,
        .port = origin.port,
        .bind_interface = options.connect.interface,
        .address_family = options.address_family,
        .sni_hostname = options.tls.sni_hostname,
        .tls_context = options.tls_context.get(),
        .version = options.version,
        .alpn_proto = options.tls.alpn_proto,
    };
}

/// Protocol dispatch seam: construct the concrete PooledConnection for a newly
/// connected stream.
[[nodiscard]] std::shared_ptr<detail::PooledConnection> make_pooled_connection(
    std::unique_ptr<net::Stream> stream, const Options& options, const std::chrono::seconds idle_timeout) {
    return std::make_shared<detail::H1Connection>(std::move(stream), options.tls_context, idle_timeout);
}

}  // namespace

class ConnectionPool::Impl {
public:
    explicit Impl(const PoolOptions pool_policy) noexcept : policy_(pool_policy) {}

    ~Impl() noexcept {
        assert(in_flight_exchanges_ == 0 && active_entries_ == 0 &&
               "ConnectionPool destroyed while exchanges are active");
        if (in_flight_exchanges_ > 0 || active_entries_ > 0) {
            std::terminate();
        }
        close();
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    void close() noexcept {
        ++epoch_;
        index_.clear_all();
    }

    [[nodiscard]] const PoolOptions& policy() const noexcept { return policy_; }

    [[nodiscard]] std::size_t idle_count() const noexcept { return index_.idle_count(); }

    [[nodiscard]] std::size_t active_count() const noexcept { return active_entries_; }

    coro::Task<std::expected<protocol::RawResponse, Error>> exchange_hop(const Origin& origin,
                                                                         const protocol::WireRequest& wire,
                                                                         const bool replay_safe, const bool force_close,
                                                                         const Options& options) {
        const InFlightGuard flight_guard{*this};
        const detail::PoolKey key = make_key(origin, options);
        bool force_fresh = false;

        for (int attempt = 0; attempt < 2; ++attempt) {
            std::expected<protocol::RawResponse, detail::ExchangeFailure> result;
            bool reused = false;
            {
                auto acquired = co_await acquire(key, origin, options, force_close, force_fresh);
                if (!acquired) {
                    co_return std::unexpected(std::move(acquired.error()));
                }
                reused = acquired->reused;
                result = co_await acquired->lease.connection().exchange(wire, options, force_close, reused);
            }
            if (result) {
                co_return std::move(*result);
            }

            if (!detail::should_retry_exchange(result.error(), wire.method, replay_safe, reused, attempt)) {
                co_return std::unexpected(std::move(result.error().error));
            }
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG("HTTP retrying {} \"{}\" on a fresh connection: {}", protocol::method_name(wire.method),
                             support::redacted_url(wire.target), result.error().error.message);
            }
            force_fresh = true;
        }

        co_return std::unexpected(Error{ErrorCode::CONNECTION_LOST, "HTTP exchange failed after replay"});
    }

private:
    class InFlightGuard {
    public:
        explicit InFlightGuard(Impl& owner) noexcept : impl_(owner) { ++impl_.in_flight_exchanges_; }

        ~InFlightGuard() noexcept {
            assert(impl_.in_flight_exchanges_ > 0);
            --impl_.in_flight_exchanges_;
        }

        InFlightGuard(const InFlightGuard&) = delete;
        InFlightGuard& operator=(const InFlightGuard&) = delete;
        InFlightGuard(InFlightGuard&&) = delete;
        InFlightGuard& operator=(InFlightGuard&&) = delete;

    private:
        Impl& impl_;
    };

    class LeaseGuard {
    public:
        LeaseGuard() noexcept = default;

        LeaseGuard(Impl& owner, std::shared_ptr<Entry> entry) noexcept
            : impl_(&owner), entry_(std::move(entry)), conn_lease_(entry_->conn().acquire_lease()) {
            ++impl_->active_entries_;
        }

        LeaseGuard(LeaseGuard&& other) noexcept
            : impl_(std::exchange(other.impl_, nullptr)), entry_(std::move(other.entry_)),
              conn_lease_(std::move(other.conn_lease_)) {}

        LeaseGuard& operator=(LeaseGuard&& other) noexcept {
            if (this != &other) {
                release();
                impl_ = std::exchange(other.impl_, nullptr);
                entry_ = std::move(other.entry_);
                conn_lease_ = std::move(other.conn_lease_);
            }
            return *this;
        }

        ~LeaseGuard() noexcept { release(); }

        LeaseGuard(const LeaseGuard&) = delete;
        LeaseGuard& operator=(const LeaseGuard&) = delete;

        [[nodiscard]] explicit operator bool() const noexcept { return entry_ != nullptr; }

        [[nodiscard]] detail::PooledConnection& connection() const noexcept { return conn_lease_.connection(); }

    private:
        void release() noexcept {
            if (entry_ == nullptr) {
                return;
            }
            Impl* owner = std::exchange(impl_, nullptr);
            auto leased = std::move(entry_);
            // Release the connection lease while `leased` keeps PooledConnection alive.
            const bool released = conn_lease_.release();
            assert(released);
            if (released) {
                owner->on_entry_idle(leased);
            }
        }

        Impl* impl_{nullptr};
        std::shared_ptr<Entry> entry_{};
        detail::PooledConnection::Lease conn_lease_{};
    };

    struct AcquiredLease {
        LeaseGuard lease;
        bool reused{false};
    };

    void on_entry_idle(const std::shared_ptr<Entry>& entry) noexcept {
        assert(active_entries_ > 0);
        --active_entries_;

        const bool keep =
            index_.is_active(*entry) && policy_.max_idle_connections > 0 && entry->conn().can_accept_exchange();
        if (!keep) {
            index_.retire(entry);
            return;
        }
        index_.return_to_idle(entry, policy_.max_idle_connections);
    }

    coro::Task<std::expected<LeaseGuard, Error>> dial(const detail::PoolKey& key, const Origin& origin,
                                                      const Options& options, const bool force_close) {
        const std::uint64_t start_epoch = epoch_;
        SPDLOG_TRACE("HTTP pool dialing {}:{}", origin.host, origin.port);
        auto addresses = co_await resolve_host(origin.host, options);
        if (!addresses) {
            co_return std::unexpected(std::move(addresses.error()));
        }
        auto stream = co_await connect_stream(origin.scheme, origin.host, *addresses, origin.port, options);
        if (!stream) {
            co_return std::unexpected(std::move(stream.error()));
        }

        auto connection = make_pooled_connection(std::move(*stream), options, policy_.idle_timeout);
        auto entry = std::make_shared<Entry>(key, std::move(connection));

        if (epoch_ != start_epoch || policy_.max_idle_connections == 0 || force_close) {
            co_return LeaseGuard{*this, std::move(entry)};
        }
        index_.register_active(entry);
        co_return LeaseGuard{*this, std::move(entry)};
    }

    coro::Task<std::expected<AcquiredLease, Error>> acquire(const detail::PoolKey& key, const Origin& origin,
                                                            const Options& options, const bool force_close,
                                                            const bool force_fresh) {
        if (!force_fresh && policy_.max_idle_connections > 0 && !force_close) {
            const auto now = co_await coro::current_time();
            index_.sweep_expired(now);

            if (auto selected = index_.checkout(key, now); selected != nullptr) {
                co_return AcquiredLease{.lease = LeaseGuard{*this, std::move(selected)}, .reused = true};
            }
        }

        auto dialed = co_await dial(key, origin, options, force_close);
        if (!dialed) {
            co_return std::unexpected(std::move(dialed.error()));
        }
        co_return AcquiredLease{.lease = std::move(*dialed), .reused = false};
    }

    PoolOptions policy_{};
    std::uint64_t epoch_{0};
    std::size_t in_flight_exchanges_{0};
    /// Counts all currently leased connections, including unindexed ones
    /// (`max_idle_connections == 0`, `force_close`, or epoch-changed dials) and
    /// active leases draining after `close()` clears `index_`. Distinct from
    /// `EntryIndex`'s `ACTIVE` entries; backs `active_connection_count()` and `~Impl()`.
    std::size_t active_entries_{0};
    EntryIndex index_;
};

namespace detail {

struct ConnectionPoolAccess {
    static coro::Task<std::expected<protocol::RawResponse, Error>> exchange_hop(
        ConnectionPool& pool, const Origin& origin, const protocol::WireRequest& wire, const bool replay_safe,
        const bool force_close, const Options& options) {
        co_return co_await pool.impl_->exchange_hop(origin, wire, replay_safe, force_close, options);
    }
};

coro::Task<std::expected<protocol::RawResponse, Error>> exchange_pooled_hop(ConnectionPool& pool, const Origin& origin,
                                                                            const protocol::WireRequest& wire,
                                                                            const bool replay_safe,
                                                                            const bool force_close,
                                                                            const Options& options) {
    co_return co_await ConnectionPoolAccess::exchange_hop(pool, origin, wire, replay_safe, force_close, options);
}

}  // namespace detail

ConnectionPool::ConnectionPool(const PoolOptions policy) : impl_(std::make_unique<Impl>(policy)) {}

ConnectionPool::~ConnectionPool() noexcept = default;

void ConnectionPool::close() noexcept {
    impl_->close();
}

const PoolOptions& ConnectionPool::policy() const noexcept {
    return impl_->policy();
}

std::size_t ConnectionPool::idle_connection_count() const noexcept {
    return impl_->idle_count();
}

std::size_t ConnectionPool::active_connection_count() const noexcept {
    return impl_->active_count();
}

}  // namespace http
