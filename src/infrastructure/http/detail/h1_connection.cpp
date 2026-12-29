//
// http — HTTP/1.x connection slot managed by ConnectionPool or one-shot hops.
//

#include "h1_connection.h"

#include <cassert>
#include <exception>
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
    : stream_(std::move(stream)), tls_context_(std::move(tls_context)), policy_(idle_timeout),
      state_(stream_ != nullptr ? State::IDLE : State::CLOSED) {}

H1Connection::~H1Connection() noexcept {
    const bool in_flight = !is_idle();
    assert(!in_flight && "H1Connection destroyed while an exchange is active");
    if (in_flight) {
        std::terminate();
    }
    drop_stream();
}

bool H1Connection::can_accept_exchange() const noexcept {
    return state_ == State::IDLE && stream_ != nullptr && stream_->connected();
}

std::optional<coro::TimePoint> H1Connection::idle_deadline() const noexcept {
    return policy_.deadline();
}

bool H1Connection::expired(const coro::TimePoint now) const noexcept {
    return policy_.expired(now);
}

void H1Connection::on_lease_acquired() noexcept {
    assert(is_idle());
    state_ = (state_ == State::IDLE) ? State::ACTIVE : State::DRAINING;
}

void H1Connection::on_lease_released() noexcept {
    assert(!is_idle());
    if (state_ == State::DRAINING) {
        state_ = State::CLOSED;
        drop_stream();
        return;
    }
    state_ = State::IDLE;
}

coro::Task<std::expected<protocol::RawResponse, ExchangeFailure>> H1Connection::exchange(
    const protocol::WireRequest& wire, const Options& options, const bool force_close, const bool reused) {
    assert(!is_idle());
    try {
        if (stream_ == nullptr) {
            state_ = State::DRAINING;
            co_return std::unexpected(ExchangeFailure{Error{ErrorCode::CONNECTION_LOST, "connection is closed"},
                                                      /*definitely_unprocessed=*/true});
        }
        if (reused) {
            if (auto ready = co_await stream_->ensure_connected(); !ready) {
                // No request byte was sent, so retrying once on a fresh
                // connection is safe even for non-idempotent methods.
                state_ = State::DRAINING;
                drop_stream();
                const auto code = ready.error() == net::IoError::TLS_HANDSHAKE_FAILED ? ErrorCode::TLS_HANDSHAKE_FAILED
                                                                                      : ErrorCode::CONNECT_FAILED;
                co_return std::unexpected(
                    ExchangeFailure{Error{code, "connection is not ready"}, /*definitely_unprocessed=*/true});
            }
        }

        auto raw = co_await protocol::exchange(*stream_, wire, options.limits, pending_);
        if (!raw) {
            state_ = State::DRAINING;
            drop_stream();
            co_return std::unexpected(ExchangeFailure{std::move(raw.error()), false});
        }

        const auto now = co_await coro::current_time();
        policy_.record(raw->framing, now);

        if (force_close || !policy_.reusable(raw->framing, closes_connection(options))) {
            state_ = State::DRAINING;
            drop_stream();
        }
        co_return std::move(*raw);
    } catch (const coro::Cancelled&) {
        state_ = State::DRAINING;
        drop_stream();
        throw;
    } catch (...) {
        state_ = State::DRAINING;
        drop_stream();
        throw;
    }
}

void H1Connection::close() noexcept {
    if (!is_idle()) {
        state_ = State::DRAINING;
        return;
    }
    state_ = State::CLOSED;
    drop_stream();
}

void H1Connection::drop_stream() noexcept {
    if (stream_ != nullptr) {
        stream_->close();
        stream_.reset();
    }
    pending_.clear();
    policy_.reset();
}

}  // namespace http::detail
