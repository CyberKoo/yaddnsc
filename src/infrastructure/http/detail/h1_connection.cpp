//
// http — HTTP/1.x connection slot managed by ConnectionPool or one-shot hops.
//

#include "h1_connection.h"

#include <cassert>
#include <expected>
#include <utility>

#include "coro/cancelled.h"
#include "coro/now.hpp"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/exchange.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/stream.h"

namespace http::detail {

H1Connection::H1Connection(std::unique_ptr<net::Stream> stream, std::shared_ptr<const net::TlsContext> tls_context,
                           const std::chrono::seconds idle_timeout) noexcept
    : stream_(std::move(stream)), tls_context_(std::move(tls_context)), idle_timeout_(idle_timeout) {}

H1Connection::~H1Connection() noexcept {
    assert(!active_ && "H1Connection destroyed while an exchange is active");
    drop_stream();
}

bool H1Connection::can_accept_exchange() const noexcept {
    return !active_ && !closed_ && !broken_ && !close_requested_ && stream_ != nullptr && stream_->connected();
}

bool H1Connection::expired(const coro::TimePoint now) const noexcept {
    if (policy_.expired(now)) {
        return true;
    }
    return idle_deadline_.has_value() && now >= *idle_deadline_;
}

void H1Connection::begin_exchange() noexcept {
    assert(!active_);
    active_ = true;
}

void H1Connection::end_exchange() noexcept {
    assert(active_);
    active_ = false;
    if (close_requested_ || closed_ || broken_) {
        close_requested_ = false;
        drop_stream();
    }
}

coro::Task<std::expected<protocol::RawResponse, ExchangeFailure>> H1Connection::exchange(
    const protocol::WireRequest& wire, const Options& options, const bool force_close, const bool reused) {
    assert(active_);
    try {
        if (stream_ == nullptr) {
            broken_ = true;
            co_return std::unexpected(
                ExchangeFailure{Error{ErrorCode::CONNECTION_LOST, "connection is closed"}, false});
        }
        if (reused) {
            if (auto ready = co_await stream_->ensure_connected(); !ready) {
                // No request byte was sent, so retrying once on a fresh
                // connection is safe even for non-idempotent methods.
                broken_ = true;
                drop_stream();
                const auto code = ready.error() == net::IoError::TLS_HANDSHAKE_FAILED ? ErrorCode::TLS_HANDSHAKE_FAILED
                                                                                      : ErrorCode::CONNECT_FAILED;
                co_return std::unexpected(
                    ExchangeFailure{Error{code, "connection is not ready"}, /*definitely_unprocessed=*/true});
            }
        }

        auto raw = co_await protocol::exchange(*stream_, wire, options.limits, pending_);
        if (!raw) {
            broken_ = true;
            drop_stream();
            co_return std::unexpected(ExchangeFailure{std::move(raw.error()), false});
        }

        const auto now = co_await coro::current_time();
        policy_.record(raw->framing, now);
        if (idle_timeout_.count() > 0) {
            idle_deadline_ = now + idle_timeout_;
        } else {
            idle_deadline_.reset();
        }

        if (force_close || !policy_.reusable(raw->framing, closes_connection(options))) {
            broken_ = true;
            drop_stream();
        }
        co_return std::move(*raw);
    } catch (const coro::Cancelled&) {
        broken_ = true;
        drop_stream();
        throw;
    } catch (...) {
        broken_ = true;
        drop_stream();
        throw;
    }
}

void H1Connection::close() noexcept {
    closed_ = true;
    if (active_) {
        close_requested_ = true;
        return;
    }
    drop_stream();
}

void H1Connection::drop_stream() noexcept {
    if (stream_ != nullptr) {
        stream_->close();
        stream_.reset();
    }
    pending_.clear();
    policy_.reset();
    idle_deadline_.reset();
}

}  // namespace http::detail
