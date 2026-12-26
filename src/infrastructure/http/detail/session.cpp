//
// http — persistent session over one reused connection.
//

#include "session.h"

#include <cassert>
#include <expected>
#include <map>
#include <span>
#include <utility>

#include <spdlog/spdlog.h>

#include "coro/cancelled.h"
#include "coro/mutex_guard.hpp"
#include "coro/now.hpp"
#include "coro/scope.hpp"
#include "infrastructure/http/detail/transport.h"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/protocol/exchange.h"
#include "infrastructure/http/protocol/wire.h"
#include "infrastructure/network/transport/stream.h"

namespace http {

Session::Session(Options options, std::string scheme, std::string host, const std::uint16_t port)
    : options_(std::move(options)), scheme_(std::move(scheme)), host_(std::move(host)), port_(port) {}

Session::~Session() {
    close();
}

coro::Task<std::expected<Response, Error>> Session::exchange(std::string target, const Request& request) {
    auto admitted = co_await admit();
    if (!admitted) {
        co_return std::unexpected(std::move(admitted.error()));
    }
    // Held for the rest of the exchange: the guard releases the session lock
    // when this frame is destroyed.
    auto guard = std::move(*admitted);
    co_return co_await exchange_locked(std::move(target), request);
}

coro::Task<std::expected<Response, Error>> Session::exchange_locked(std::string target, const Request& request) {
    assert(mutex_.locked());
    try {
        // A close() that arrived while an exchange held the guard is honoured now,
        // under the guard, before the connection is reused.
        if (close_requested_) {
            close_requested_ = false;
            drop_connection();
        }

        // An expired keep-alive deadline retires the connection before reuse.
        if (stream_ != nullptr && policy_.expired(co_await coro::current_time())) {
            SPDLOG_TRACE("HTTP keep-alive connection to {}:{} expired, dropping", host_, port_);
            drop_connection();
        }
        const bool reused = stream_ != nullptr && stream_->connected();

        // Validate request + target and build wire form before touching the connection.
        auto wire = build_validated_wire_request(request, scheme_, host_, port_, std::move(target), options_);
        if (!wire) {
            co_return std::unexpected(std::move(wire.error()));
        }

        if (auto ready = co_await ensure_stream(); !ready) {
            co_return std::unexpected(std::move(ready.error()));
        }

        auto raw = co_await exchange_attempt(*wire, request.replay_safe, reused);
        if (!raw) {
            co_return std::unexpected(std::move(raw.error()));
        }

        policy_.record(raw->framing, co_await coro::current_time());
        if (!policy_.reusable(raw->framing, closes_connection(options_))) {
            drop_connection();
        }
        // A close() requested mid-exchange drops the connection as soon as the
        // exchange completes, still under the guard.
        if (close_requested_) {
            close_requested_ = false;
            drop_connection();
        }
        co_return Response{raw->status, std::move(raw->body), std::move(raw->headers), std::move(raw->trailers)};
    } catch (const coro::Cancelled&) {
        drop_connection();
        throw;
    } catch (...) {
        // A partially exchanged response cannot be reused after a defect.
        drop_connection();
        throw;
    }
}

coro::Task<std::expected<coro::AsyncMutex::Guard, Error>> Session::admit() {
    // Waiting semantics: a second concurrent exchange queues here instead of
    // being rejected. A cancelled wait leaves the session untouched.
    auto wait = [this]() -> coro::Task<coro::AsyncMutex::Guard> { co_return co_await mutex_.lock(); };
    if (options_.queue_timeout.count() > 0) {
        auto queued = co_await coro::with_timeout(options_.queue_timeout, wait);
        if (queued.timed_out) {
            co_return std::unexpected(Error{ErrorCode::QUEUE_TIMEOUT, "HTTP session queue timed out"});
        }
        co_return std::move(*queued);
    }
    co_return co_await wait();
}

coro::Task<std::expected<protocol::RawResponse, Error>> Session::exchange_attempt(const protocol::WireRequest& wire,
                                                                                  const bool replay_safe,
                                                                                  const bool reused) {
    auto raw = co_await protocol::exchange(*stream_, wire, options_.limits, pending_);
    if (raw) {
        co_return raw;
    }
    const bool retry =
        raw.error().code == ErrorCode::CONNECTION_LOST && SessionPolicy::may_replay(wire.method, replay_safe, reused);
    // A failed exchange can leave unread bytes on the stream, so it is never
    // reused: either the retry rebuilds it or the failure is reported.
    drop_connection();
    if (!retry) {
        co_return std::unexpected(std::move(raw.error()));
    }
    SPDLOG_DEBUG("HTTP session connection lost for {}:{}; reconnecting and replaying", host_, port_);
    if (auto ready = co_await ensure_stream(); !ready) {
        co_return std::unexpected(std::move(ready.error()));
    }
    raw = co_await protocol::exchange(*stream_, wire, options_.limits, pending_);
    if (!raw) {
        drop_connection();
    }
    co_return raw;
}

coro::Task<std::expected<void, Error>> Session::ensure_stream() {
    if (stream_ != nullptr && stream_->connected()) {
        if (auto ready = co_await stream_->ensure_connected(); !ready) {
            drop_connection();
            const auto code = ready.error() == net::IoError::TLS_HANDSHAKE_FAILED ? ErrorCode::TLS_HANDSHAKE_FAILED
                                                                                  : ErrorCode::CONNECT_FAILED;
            co_return std::unexpected(Error{code, "connection is not ready"});
        }
        co_return {};
    }
    // A dead or absent connection is dropped so every reconnect re-resolves
    // the hostname and preserves connect_stream()'s TLS/connect error mapping.
    drop_connection();
    SPDLOG_TRACE("HTTP session connecting to {}:{}", host_, port_);
    auto addresses = co_await resolve_host(host_, options_);
    if (!addresses) {
        co_return std::unexpected(std::move(addresses.error()));
    }
    auto stream = co_await connect_stream(scheme_, host_, *addresses, port_, options_);
    if (!stream) {
        co_return std::unexpected(std::move(stream.error()));
    }
    stream_ = std::move(*stream);
    co_return {};
}

void Session::close() noexcept {
    // Never touch stream_ outside the session guard: an in-flight exchange
    // borrows it by reference for the whole exchange. While the mutex is held
    // the close is deferred to the guard's next checkpoint inside exchange();
    // an idle session drops the connection immediately.
    if (mutex_.locked()) {
        close_requested_ = true;
        return;
    }
    drop_connection();
}

void Session::drop_connection() noexcept {
    if (stream_ != nullptr) {
        stream_->close();
        stream_.reset();
    }
    pending_.clear();
    policy_.reset();
}

}  // namespace http
