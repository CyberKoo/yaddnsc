//
// http — independent, loop-local LRU connection pool shared across HTTP exchanges.
//

#include "connection_pool.h"

#include <cassert>
#include <cstdint>
#include <expected>
#include <list>
#include <ranges>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "coro/now.hpp"
#include "coro/task.hpp"
#include "coro/time.h"
#include "infrastructure/http/detail/h1_connection.h"
#include "infrastructure/http/detail/pool_key.h"
#include "infrastructure/http/detail/pooled_connection.h"
#include "infrastructure/http/detail/session_policy.h"
#include "infrastructure/http/detail/transport.h"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/exchange.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/http/types.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/transport/stream.h"

namespace http {
namespace {

struct Entry {
    detail::PoolKey key;
    std::shared_ptr<detail::PooledConnection> conn;
    std::list<std::shared_ptr<Entry>>::iterator lru_it{};
    bool in_lru{false};
    bool in_pool{false};
    bool retired{false};
    bool active_tracked{false};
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

}  // namespace

struct ConnectionPool::Impl {
    explicit Impl(const PoolOptions pool_policy) noexcept : policy(pool_policy) {}

    ~Impl() noexcept {
        close();
        assert(active_entries == 0 && "ConnectionPool destroyed while exchanges are active");
    }

    void register_entry(const std::shared_ptr<Entry>& entry) {
        by_key[entry->key].push_back(entry);
        entry->in_pool = true;
    }

    void remove_from_lru(Entry& entry) noexcept {
        if (!entry.in_lru) {
            return;
        }
        lru_idle.erase(entry.lru_it);
        entry.in_lru = false;
    }

    void remove_from_bucket(const std::shared_ptr<Entry>& entry) noexcept {
        const auto it = by_key.find(entry->key);
        if (it == by_key.end()) {
            return;
        }
        std::erase(it->second, entry);
        if (it->second.empty()) {
            by_key.erase(it);
        }
    }

    void sweep_expired(const coro::TimePoint now) noexcept {
        for (auto it = lru_idle.begin(); it != lru_idle.end();) {
            const auto entry = *it;
            if (!entry->conn->can_accept_exchange() || entry->conn->expired(now)) {
                it = lru_idle.erase(it);
                entry->in_lru = false;
                entry->in_pool = false;
                entry->retired = true;
                remove_from_bucket(entry);
                entry->conn->close();
            } else {
                ++it;
            }
        }
    }

    void evict_if_over_limit() noexcept {
        while (lru_idle.size() > policy.max_idle_connections) {
            const auto evicted = lru_idle.back();
            lru_idle.pop_back();
            evicted->in_lru = false;
            evicted->in_pool = false;
            evicted->retired = true;
            remove_from_bucket(evicted);
            evicted->conn->close();
        }
    }

    void begin_lease(Entry& entry) noexcept {
        remove_from_lru(entry);
        entry.conn->begin_exchange();
        if (!entry.active_tracked) {
            entry.active_tracked = true;
            ++active_entries;
        }
    }

    void release_lease(const std::shared_ptr<Entry>& entry) noexcept {
        entry->conn->end_exchange();
        if (!entry->conn->idle()) {
            return;
        }
        if (entry->active_tracked) {
            entry->active_tracked = false;
            assert(active_entries > 0);
            --active_entries;
        }

        const bool keep =
            entry->in_pool && !entry->retired && policy.max_idle_connections > 0 && entry->conn->can_accept_exchange();
        if (!keep) {
            if (entry->in_pool) {
                entry->in_pool = false;
                entry->retired = true;
                remove_from_bucket(entry);
            }
            entry->conn->close();
            return;
        }

        lru_idle.push_front(entry);
        entry->lru_it = lru_idle.begin();
        entry->in_lru = true;
        evict_if_over_limit();
    }

    coro::Task<std::expected<std::shared_ptr<Entry>, Error>> dial(const detail::PoolKey& key, const Origin& origin,
                                                                  const Options& options, const bool force_close) {
        const std::uint64_t start_epoch = epoch;
        SPDLOG_TRACE("HTTP pool dialing {}:{}", origin.host, origin.port);
        auto addresses = co_await resolve_host(origin.host, options);
        if (!addresses) {
            co_return std::unexpected(std::move(addresses.error()));
        }
        auto stream = co_await connect_stream(origin.scheme, origin.host, *addresses, origin.port, options);
        if (!stream) {
            co_return std::unexpected(std::move(stream.error()));
        }

        // H2 ALPN dispatch seam: once TlsStream exposes selected_alpn() and
        // H2Connection is implemented, inspect negotiated ALPN here to construct
        // either H2Connection or H1Connection on the already-connected stream.
        auto connection =
            std::make_shared<detail::H1Connection>(std::move(*stream), options.tls_context, policy.idle_timeout);
        auto entry = std::make_shared<Entry>(Entry{.key = key, .conn = std::move(connection)});

        if (epoch != start_epoch || policy.max_idle_connections == 0 || force_close) {
            entry->retired = true;
            co_return entry;
        }
        register_entry(entry);
        co_return entry;
    }

    coro::Task<std::expected<std::pair<std::shared_ptr<Entry>, bool>, Error>> acquire(const detail::PoolKey& key,
                                                                                      const Origin& origin,
                                                                                      const Options& options,
                                                                                      const bool force_close,
                                                                                      const bool force_fresh) {
        if (!force_fresh && policy.max_idle_connections > 0 && !force_close) {
            const auto now = co_await coro::current_time();
            sweep_expired(now);

            if (const auto it = by_key.find(key); it != by_key.end()) {
                // Prefer a healthy multiplexed connection (reserved for HTTP/2).
                // Note: `active_tracked` stays set until the final lease ends
                // (`conn->idle()` becomes true inside `release_lease`).
                for (const auto& candidate : it->second) {
                    if (!candidate->retired && candidate->conn->multiplexed() &&
                        candidate->conn->can_accept_exchange() && !candidate->conn->expired(now)) {
                        co_return std::pair{candidate, true};
                    }
                }
                // Otherwise pick the most recently used idle non-multiplexed entry.
                std::shared_ptr<Entry> selected;
                for (const auto& candidate : lru_idle) {
                    if (!candidate->retired && !candidate->conn->multiplexed() && candidate->key == key &&
                        candidate->conn->can_accept_exchange() && !candidate->conn->expired(now)) {
                        selected = candidate;
                        break;
                    }
                }
                if (selected != nullptr) {
                    remove_from_lru(*selected);
                    co_return std::pair{std::move(selected), true};
                }
            }
        }

        auto dialed = co_await dial(key, origin, options, force_close);
        if (!dialed) {
            co_return std::unexpected(std::move(dialed.error()));
        }
        co_return std::pair{std::move(*dialed), false};
    }

    void close() noexcept {
        ++epoch;
        auto buckets = std::exchange(by_key, {});
        auto idle = std::exchange(lru_idle, {});
        for (const auto& entry : idle) {
            entry->in_lru = false;
        }
        for (const auto& entries : buckets | std::views::values) {
            for (const auto& entry : entries) {
                entry->in_pool = false;
                entry->retired = true;
                entry->conn->close();
            }
        }
    }

    struct LeaseGuard {
        LeaseGuard(Impl& owner, std::shared_ptr<Entry> entry) noexcept : impl_(&owner), entry_(std::move(entry)) {
            impl_->begin_lease(*entry_);
        }

        ~LeaseGuard() noexcept {
            if (entry_ != nullptr) {
                impl_->release_lease(entry_);
            }
        }

        LeaseGuard(const LeaseGuard&) = delete;
        LeaseGuard& operator=(const LeaseGuard&) = delete;
        LeaseGuard(LeaseGuard&&) = delete;
        LeaseGuard& operator=(LeaseGuard&&) = delete;

        [[nodiscard]] detail::PooledConnection& connection() const noexcept { return *entry_->conn; }

    private:
        Impl* impl_;
        std::shared_ptr<Entry> entry_;
    };

    coro::Task<std::expected<protocol::RawResponse, Error>> exchange_hop(const Origin& origin,
                                                                         const protocol::WireRequest& wire,
                                                                         const bool replay_safe, const bool force_close,
                                                                         const Options& options) {
        const detail::PoolKey key = make_key(origin, options);
        bool force_fresh = false;

        for (int attempt = 0; attempt < 2; ++attempt) {
            auto acquired = co_await acquire(key, origin, options, force_close, force_fresh);
            if (!acquired) {
                co_return std::unexpected(std::move(acquired.error()));
            }
            auto [entry, reused] = std::move(*acquired);

            std::expected<protocol::RawResponse, detail::ExchangeFailure> result;
            {
                const LeaseGuard guard{*this, std::move(entry)};
                result = co_await guard.connection().exchange(wire, options, force_close, reused);
            }
            if (result) {
                co_return std::move(*result);
            }

            if (!should_retry_exchange(result.error(), wire.method, replay_safe, reused, attempt)) {
                co_return std::unexpected(std::move(result.error().error));
            }
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG("HTTP retrying {} \"{}\" on a fresh connection: {}", protocol::method_name(wire.method),
                             redacted_url(wire.target), result.error().error.message);
            }
            force_fresh = true;
        }

        co_return std::unexpected(Error{ErrorCode::CONNECTION_LOST, "HTTP exchange failed after replay"});
    }

    PoolOptions policy{};
    std::uint64_t epoch{0};
    std::size_t active_entries{0};
    std::unordered_map<detail::PoolKey, std::vector<std::shared_ptr<Entry>>, detail::PoolKeyHash> by_key;
    /// Front = most recently used idle entry; back = eviction candidate.
    std::list<std::shared_ptr<Entry>> lru_idle;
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
    return impl_->policy;
}

std::size_t ConnectionPool::idle_connection_count() const noexcept {
    return impl_->lru_idle.size();
}

std::size_t ConnectionPool::active_connection_count() const noexcept {
    return impl_->active_entries;
}

}  // namespace http
