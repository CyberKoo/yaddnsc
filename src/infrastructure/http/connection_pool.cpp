//
// http — independent, loop-local LRU connection pool shared across HTTP exchanges.
//

#include "connection_pool.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <string>
#include <utility>

#include <spdlog/spdlog.h>

#include "coro/now.hpp"
#include "coro/task.hpp"
#include "infrastructure/http/detail/hop_exchange.h"
#include "infrastructure/http/detail/pool_entry_index.h"
#include "infrastructure/http/detail/pool_key.h"
#include "infrastructure/http/detail/pooled_connection.h"
#include "infrastructure/http/detail/protocol_negotiation.h"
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

[[nodiscard]] detail::PoolKey make_key(const Origin& origin, const Options& options) {
    return detail::PoolKey{
        .scheme = origin.scheme,
        .host = origin.host,
        .port = origin.port,
        .bind_interface = options.connect.interface,
        .address_family = options.address_family,
        .sni_hostname = options.tls.sni_hostname,
        .tls_context = options.tls_context.get(),
        .h2_runtime = options.h2_runtime.get(),
        .version = options.version,
        .alpn_proto = options.tls.alpn_proto,
    };
}

}  // namespace

class ConnectionPool::Impl {
public:
    explicit Impl(const PoolOptions pool_policy) noexcept : policy_(pool_policy) {}

    ~Impl() noexcept {
        assert(in_flight_exchanges_ == 0 && active_connections_ == 0 &&
               "ConnectionPool destroyed while exchanges are active");
        if (in_flight_exchanges_ > 0 || active_connections_ > 0) {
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

    [[nodiscard]] std::size_t active_count() const noexcept { return active_connections_; }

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
                if (logging::level_enabled(spdlog::level::debug)) {
                    SPDLOG_DEBUG(R"({} {} "{}://{}{}" -> {}, {} bytes{})", http_version_label(result->framing.version),
                                 protocol::method_name(wire.method), origin.scheme,
                                 make_host_header(origin.scheme, origin.host, origin.port),
                                 support::redacted_url(wire.target), result->status, result->body.size(),
                                 reused ? ", reused" : "");
                }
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

        LeaseGuard(Impl& owner, std::shared_ptr<detail::PoolEntry> entry) noexcept
            : impl_(&owner), entry_(std::move(entry)), conn_lease_(entry_->conn().acquire_lease()) {
            if (entry_->acquire_lease_ref()) {
                ++impl_->active_connections_;
            }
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
            if (released && leased->release_lease_ref()) {
                owner->on_entry_idle(leased);
            }
        }

        Impl* impl_{nullptr};
        std::shared_ptr<detail::PoolEntry> entry_{};
        detail::PooledConnection::Lease conn_lease_{};
    };

    struct AcquiredLease {
        LeaseGuard lease;
        bool reused{false};
    };

    void on_entry_idle(const std::shared_ptr<detail::PoolEntry>& entry) noexcept {
        assert(active_connections_ > 0);
        --active_connections_;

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

        auto connection = detail::make_negotiated_connection(std::move(*stream), origin, options, policy_.idle_timeout);
        if (!connection.has_value()) {
            co_return std::unexpected(std::move(connection.error()));
        }
        auto entry = std::make_shared<detail::PoolEntry>(key, std::move(*connection));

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
    /// Counts distinct connections with at least one active lease (including
    /// unindexed ones and connections draining after `close()`).
    std::size_t active_connections_{0};
    detail::PoolEntryIndex index_;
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
