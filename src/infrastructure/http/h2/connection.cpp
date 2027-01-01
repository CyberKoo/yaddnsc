#include "connection.h"

#include <cassert>
#include <exception>
#include <utility>

#include "coro/cancelled.h"
#include "coro/now.hpp"
#include "infrastructure/http/h2/headers.h"
#include "infrastructure/http/h2/io_pump.h"
#include "infrastructure/http/h2/session.h"
#include "infrastructure/http/h2/stream_table.h"
#include "infrastructure/http/h2_runtime.h"
#include "infrastructure/network/transport/step_stream.h"
#include "infrastructure/network/transport/stream.h"

namespace http::detail {
namespace {

[[nodiscard]] constexpr coro::TimePoint saturated_add_seconds(const coro::TimePoint now,
                                                              const std::chrono::seconds delta) noexcept {
    constexpr auto max_seconds = std::chrono::duration_cast<std::chrono::seconds>(coro::Duration::max());
    const coro::Duration elapsed = now.time_since_epoch();
    if (delta > std::chrono::seconds::zero()) {
        if (delta > max_seconds) {
            return coro::TimePoint::max();
        }
        const auto delay = std::chrono::duration_cast<coro::Duration>(delta);
        if (elapsed > coro::Duration::max() - delay) {
            return coro::TimePoint::max();
        }
        return coro::TimePoint{elapsed + delay};
    }
    return now;
}

}  // namespace

H2Connection::H2Connection(std::unique_ptr<net::Stream> stream, std::shared_ptr<const net::TlsContext> tls_context,
                           std::shared_ptr<const H2Runtime> runtime, std::string scheme, std::string authority,
                           const std::chrono::seconds idle_timeout) noexcept
    : tls_context_(std::move(tls_context)), runtime_(std::move(runtime)), scheme_(std::move(scheme)),
      authority_(std::move(authority)), idle_timeout_(idle_timeout), stream_(std::move(stream)) {}

H2Connection::~H2Connection() noexcept {
    assert(active_leases_ == 0 && "H2Connection destroyed while exchanges are active");
    if (active_leases_ != 0) {
        std::terminate();
    }
    drop_connection();
}

std::expected<std::unique_ptr<H2Connection>, Error> H2Connection::create(
    std::unique_ptr<net::Stream> stream, std::shared_ptr<const net::TlsContext> tls_context,
    std::shared_ptr<const H2Runtime> runtime, std::string scheme, std::string authority,
    const std::chrono::seconds idle_timeout) {
    if (stream == nullptr || stream->as_step_stream() == nullptr) {
        if (stream != nullptr) {
            stream->close();
        }
        return std::unexpected(
            Error{ErrorCode::UNSUPPORTED_PROTOCOL, "Transport does not support non-blocking step I/O for HTTP/2"});
    }
    if (!runtime) {
        stream->close();
        return std::unexpected(Error{ErrorCode::UNSUPPORTED_PROTOCOL, "HTTP/2 runtime is not loaded"});
    }
    auto conn =
        std::unique_ptr<H2Connection>(new H2Connection(std::move(stream), std::move(tls_context), std::move(runtime),
                                                       std::move(scheme), std::move(authority), idle_timeout));
    if (auto init = conn->initialize(); !init.has_value()) {
        return std::unexpected(std::move(init.error()));
    }
    return conn;
}

std::expected<void, Error> H2Connection::initialize() {
    net::StepStream* step = stream_->as_step_stream();
    table_ = std::make_unique<H2StreamTable>();
    auto session = H2Session::create(runtime_, *table_);
    if (!session.has_value()) {
        return std::unexpected(std::move(session.error()));
    }
    session_ = std::move(*session);
    pump_ = std::make_unique<H2IoPump>(*step, *session_, *table_);
    state_ = State::ACTIVE;
    return {};
}

bool H2Connection::can_accept_exchange() const noexcept {
    return state_ == State::ACTIVE && stream_ != nullptr && stream_->connected() && session_ != nullptr &&
           session_->is_healthy() && pump_ != nullptr && pump_->is_usable() &&
           active_leases_ < session_->max_concurrent_streams();
}

std::optional<coro::TimePoint> H2Connection::idle_deadline() const noexcept {
    if (active_leases_ > 0) {
        return std::nullopt;
    }
    return idle_deadline_;
}

bool H2Connection::expired(const coro::TimePoint now) const noexcept {
    if (active_leases_ > 0 || !idle_deadline_.has_value()) {
        return false;
    }
    return now >= *idle_deadline_;
}

void H2Connection::on_lease_acquired() noexcept {
    ++active_leases_;
    idle_deadline_.reset();
}

void H2Connection::on_lease_released() noexcept {
    assert(active_leases_ > 0);
    --active_leases_;
    if (active_leases_ > 0) {
        return;
    }
    if (state_ != State::ACTIVE || pump_ == nullptr || !pump_->is_usable() || session_ == nullptr ||
        !session_->is_healthy()) {
        drop_connection();
        return;
    }
    if (idle_timeout_ > std::chrono::seconds::zero() && last_activity_.has_value()) {
        idle_deadline_ = saturated_add_seconds(*last_activity_, idle_timeout_);
    }
}

void H2Connection::begin_draining() noexcept {
    if (state_ == State::ACTIVE) {
        state_ = State::DRAINING;
    }
}

coro::Task<std::expected<protocol::RawResponse, ExchangeFailure>> H2Connection::exchange(
    const protocol::WireRequest& wire, const Options& options, const bool force_close, const bool reused) {
    assert(active_leases_ > 0);

    if (state_ == State::CLOSED || pump_ == nullptr || session_ == nullptr || table_ == nullptr) {
        co_return std::unexpected(ExchangeFailure{Error{ErrorCode::CONNECTION_LOST, "HTTP/2 connection is closed"},
                                                  /*definitely_unprocessed=*/true});
    }

    if (idle_timeout_ > std::chrono::seconds::zero()) {
        last_activity_ = co_await coro::current_time();
    }

    auto h2_headers = protocol::build_h2_request_headers(wire, scheme_, authority_);
    if (!h2_headers.has_value()) {
        co_return std::unexpected(ExchangeFailure{std::move(h2_headers.error()), /*definitely_unprocessed=*/true});
    }

    if (reused && !pump_->probe_nonblocking()) {
        begin_draining();
        co_return std::unexpected(
            ExchangeFailure{Error{ErrorCode::CONNECTION_LOST, "HTTP/2 connection is no longer healthy"},
                            /*definitely_unprocessed=*/true});
    }

    auto submitted = session_->submit_request(*h2_headers, wire.body, wire.method, options.limits);
    if (!submitted.has_value()) {
        if (!pump_->is_usable() || !session_->is_healthy()) {
            begin_draining();
        }
        co_return std::unexpected(ExchangeFailure{std::move(submitted.error()), /*definitely_unprocessed=*/true});
    }
    const std::int32_t stream_id = *submitted;

    std::exception_ptr pending_exception;
    try {
        pump_->wake_for_write();
        co_await pump_->drive_until_stream_done(stream_id);
    } catch (const coro::Cancelled&) {
        if (session_ != nullptr && table_ != nullptr) {
            session_->cancel_stream(stream_id);
            table_->erase_stream(stream_id);
            if (pump_ != nullptr) {
                pump_->wake_for_write();
            }
        }
        if (pump_ == nullptr || !pump_->is_usable() || session_ == nullptr || !session_->is_healthy()) {
            begin_draining();
        }
        pending_exception = std::current_exception();
    } catch (...) {
        if (session_ != nullptr && table_ != nullptr) {
            session_->cancel_stream(stream_id);
            table_->erase_stream(stream_id);
            if (pump_ != nullptr) {
                pump_->wake_for_write();
            }
        }
        if (pump_ == nullptr || !pump_->is_usable() || session_ == nullptr || !session_->is_healthy()) {
            begin_draining();
        }
        pending_exception = std::current_exception();
    }

    if (pending_exception) {
        if (state_ == State::ACTIVE && idle_timeout_ > std::chrono::seconds::zero()) {
            last_activity_ = co_await coro::current_time();
        }
        std::rethrow_exception(pending_exception);
    }

    auto result = table_->take_result(stream_id);
    if (force_close || !pump_->is_usable() || !session_->is_healthy()) {
        begin_draining();
    } else if (idle_timeout_ > std::chrono::seconds::zero()) {
        last_activity_ = co_await coro::current_time();
    }

    if (!result.has_value()) {
        co_return std::unexpected(
            ExchangeFailure{Error{ErrorCode::CONNECTION_LOST, "HTTP/2 stream ended without a result"}, false});
    }
    co_return std::move(*result);
}

void H2Connection::close() noexcept {
    if (state_ == State::CLOSED) {
        return;
    }
    if (active_leases_ > 0) {
        state_ = State::DRAINING;
        return;
    }
    drop_connection();
}

void H2Connection::drop_connection() noexcept {
    state_ = State::CLOSED;
    idle_deadline_.reset();
    last_activity_.reset();
    if (session_ != nullptr && pump_ != nullptr && stream_ != nullptr && stream_->connected()) {
        session_->send_goaway_no_error();
        pump_->best_effort_flush_nonblocking();
    }
    pump_.reset();
    session_.reset();
    if (stream_ != nullptr) {
        stream_->close();
        stream_.reset();
    }
    table_.reset();
}

}  // namespace http::detail
