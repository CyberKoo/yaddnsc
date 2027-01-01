//
// net — OpenSslQuicConnection lifecycle, open_stream, and accept_stream
// (OpenSSL >= 3.2 QUIC client).
//

#include "connection.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include "coro/checkpoint.hpp"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/quic/detail/ssl_error_log.h"
#include "infrastructure/network/quic/detail/ssl_setup.h"
#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/quic/stream.h"
#include "infrastructure/network/tls/detail/ssl_util.h"

namespace net {

OpenSslQuicConnection::OpenSslQuicConnection(domain::InetAddress address, const std::uint16_t port,
                                             std::shared_ptr<const QuicContext> context, ConnectOptions options,
                                             TlsOptions tls_options, QuicOptions quic_options)
    : address_(address), port_(port), connect_options_(std::move(options)), tls_options_(std::move(tls_options)),
      quic_options_(quic_options), context_(std::move(context)) {}

OpenSslQuicConnection::~OpenSslQuicConnection() noexcept {
    assert(registry_.live_count() == 0 && "QuicConnection destroyed while QuicStream instances are still alive");
    assert(active_ops_ == 0 && pending_connects_ == 0 &&
           "QuicConnection destroyed while connection operations are still in progress");
    if (registry_.live_count() > 0 || active_ops_ > 0 || pending_connects_ > 0) {
        std::terminate();
    }
    close();
    assert(registry_.active_count() == 0 && registry_.stale_failed_count() == 0);
}

std::string OpenSslQuicConnection::peer_label() const {
    return detail::format_peer_label(tls_options_, address_, port_);
}

bool OpenSslQuicConnection::is_connection_usable(const void* context) noexcept {
    const auto* self = static_cast<const OpenSslQuicConnection*>(context);
    if (!self->transport_) {
        return false;
    }
    if (self->state_ == ConnectionState::ESTABLISHED) {
        return self->connected();
    }
    return self->state_ == ConnectionState::HANDSHAKING;
}

void OpenSslQuicConnection::drive_events() noexcept {
    if (!transport_) {
        return;
    }
    SSL_handle_events(transport_.ssl());
    if (observe_connection_closed()) {
        return;
    }
    io_pump_.wake_all();
}

void OpenSslQuicConnection::flush_if_write_desired() noexcept {
#ifdef SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT
    if (transport_ && SSL_net_write_desired(transport_.ssl()) != 0) {
        drive_events();
    }
#else
    wake_io();
#endif
}

void OpenSslQuicConnection::wake_io() noexcept {
    io_pump_.wake_all();
}

void OpenSslQuicConnection::finish_operation() noexcept {
    assert(active_ops_ > 0);
    --active_ops_;
    if (active_ops_ == 0 && (state_ == ConnectionState::CLOSING || state_ == ConnectionState::FAILED)) {
        teardown_now();
    }
}

void OpenSslQuicConnection::attach_stream(const std::uint64_t id, quic::detail::ManagedStream& stream) {
    registry_.attach_stream(id, stream);
}

void OpenSslQuicConnection::on_stream_destroyed() noexcept {
    registry_.on_stream_destroyed();
}

void OpenSslQuicConnection::unregister_stream(const std::uint64_t id,
                                              const quic::detail::ManagedStream& stream) noexcept {
    registry_.unregister_stream(id, stream);
}

void OpenSslQuicConnection::release_stale_failed_stream() noexcept {
    if (registry_.release_stale_failed_stream() && active_ops_ == 0 && !transport_ &&
        state_ == ConnectionState::FAILED) {
        state_ = ConnectionState::CLOSED;
    }
}

void OpenSslQuicConnection::mark_connection_failed(const std::optional<std::uint64_t> app_code) noexcept {
    // CLOSING is monotonic: an intentional close must never be overwritten by
    // FAILED, otherwise the last exiting operation skips SSL_shutdown_ex().
    if (state_ == ConnectionState::ESTABLISHED || state_ == ConnectionState::HANDSHAKING) {
        state_ = ConnectionState::FAILED;
    }
    // Preserve the first observed peer application close code.
    if (app_code.has_value() && !last_close_app_error_.has_value()) {
        last_close_app_error_ = app_code;
    }
    registry_.notify_connection_failed(last_close_app_error_);
    io_pump_.wake_all();
    if (active_ops_ == 0) {
        teardown_now();
    }
}

bool OpenSslQuicConnection::observe_connection_closed() noexcept {
    if (!transport_) {
        return false;
    }
    if (state_ == ConnectionState::FAILED) {
        // Backfill a late peer application close code while transport_ is still
        // live, without re-notifying streams.
        if (!last_close_app_error_.has_value()) {
            std::optional<std::uint64_t> app_code;
            if (quic::query_conn_closed(transport_.ssl(), app_code) && app_code.has_value()) {
                last_close_app_error_ = app_code;
            }
        }
        return false;
    }
    if (state_ != ConnectionState::ESTABLISHED) {
        return false;
    }
    std::optional<std::uint64_t> app_code;
    if (!quic::query_conn_closed(transport_.ssl(), app_code)) {
        return false;
    }
    mark_connection_failed(app_code);
    return true;
}

bool OpenSslQuicConnection::check_connected() noexcept {
    assert(state_ != ConnectionState::ESTABLISHED || static_cast<bool>(transport_));
    if (state_ == ConnectionState::FAILED) {
        [[maybe_unused]] const bool observed = observe_connection_closed();
        return false;
    }
    if (state_ != ConnectionState::ESTABLISHED || !transport_) {
        return false;
    }
    return !observe_connection_closed();
}

void OpenSslQuicConnection::fail_connection() noexcept {
    std::optional<std::uint64_t> app_code;
    if (transport_) {
        [[maybe_unused]] const bool closed = quic::query_conn_closed(transport_.ssl(), app_code);
    }
    mark_connection_failed(app_code);
}

void OpenSslQuicConnection::teardown_now() noexcept {
    // Cancel active poll/waiters before freeing stream SSLs, connection SSL, and UDP fd.
    io_pump_.reset();

    const bool mark_stale_failed = state_ == ConnectionState::FAILED;
    registry_.teardown_all(last_close_app_error_, mark_stale_failed);

    if (transport_ && (state_ == ConnectionState::ESTABLISHED || state_ == ConnectionState::CLOSING)) {
        const SSL_SHUTDOWN_EX_ARGS shutdown_args{.quic_error_code = quic_options_.app_errors.graceful_close,
                                                 .quic_reason = nullptr};
        std::uint64_t flags = SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_BLOCK;
#ifdef SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH
        flags |= SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH;
#endif
        if (SSL_shutdown_ex(transport_.ssl(), flags, &shutdown_args, sizeof(shutdown_args)) != 1) {
            ERR_clear_error();
        }
        SSL_handle_events(transport_.ssl());
    }
    state_ =
        (mark_stale_failed && registry_.stale_failed_count() > 0) ? ConnectionState::FAILED : ConnectionState::CLOSED;
    transport_.reset();
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::wait_for_io() {
    auto waited =
        co_await io_pump_.wait(transport_.ssl(), transport_.fd(), &OpenSslQuicConnection::is_connection_usable, this);
    // Defensive guard: is_connection_usable() normally catches already-closed
    // ESTABLISHED connections inside io_pump_.wait().
    if (waited && observe_connection_closed()) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    co_return waited;
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::drive_handshake(const std::string_view peer_label) {
    co_await coro::checkpoint();
    for (;;) {
        if (!is_connection_usable(this)) {
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
        ERR_clear_error();
        const int result = SSL_connect(transport_.ssl());
        if (result == 1) {
            SSL_handle_events(transport_.ssl());
            co_return {};
        }
        switch (detail::classify_ssl_error(SSL_get_error(transport_.ssl(), result))) {
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                SSL_handle_events(transport_.ssl());
                if (auto waited = co_await io_pump_.wait(transport_.ssl(), transport_.fd(),
                                                         &OpenSslQuicConnection::is_connection_usable, this);
                    !waited) {
                    co_return std::unexpected(waited.error());
                }
                break;
            case detail::SslWaitAction::END_OF_STREAM:
            case detail::SslWaitAction::FAILED:
                quic::detail::clear_or_debug_handshake_error(peer_label);
                co_return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
        }
    }
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::ensure_connected() {
    class PendingConnectGuard {
    public:
        explicit PendingConnectGuard(std::size_t& pending) noexcept : count_(pending) { ++count_; }

        ~PendingConnectGuard() noexcept { --count_; }

        PendingConnectGuard(const PendingConnectGuard&) = delete;
        PendingConnectGuard& operator=(const PendingConnectGuard&) = delete;
        PendingConnectGuard(PendingConnectGuard&&) = delete;
        PendingConnectGuard& operator=(PendingConnectGuard&&) = delete;

    private:
        std::size_t& count_;
    };

    // Register before the first checkpoint so close() or destruction during
    // that suspension is observed by both close_epoch_ and ~OpenSslQuicConnection().
    const PendingConnectGuard connect_guard{pending_connects_};
    const std::uint64_t entry_close_epoch = close_epoch_;
    co_await coro::checkpoint();
    if (close_epoch_ != entry_close_epoch) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    auto guard = co_await connect_mutex_.lock();
    if (close_epoch_ != entry_close_epoch) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (check_connected()) {
        co_return {};
    }
    if (active_ops_ > 0 || (state_ == ConnectionState::FAILED && registry_.has_active_or_stale_streams())) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    teardown_now();

    auto prepared = quic::detail::prepare_quic_transport(address_, port_, context_.get(), connect_options_,
                                                         tls_options_, quic_options_);
    if (!prepared) {
        teardown_now();
        co_return std::unexpected(prepared.error());
    }
    const std::string peer = peer_label();
    last_close_app_error_.reset();
    transport_ = std::move(*prepared);
    state_ = ConnectionState::HANDSHAKING;

    {
        struct HandshakeExitGuard {
            explicit HandshakeExitGuard(OpenSslQuicConnection& owner) noexcept : self(owner) {}

            HandshakeExitGuard(const HandshakeExitGuard&) = delete;
            HandshakeExitGuard& operator=(const HandshakeExitGuard&) = delete;
            HandshakeExitGuard(HandshakeExitGuard&&) = delete;
            HandshakeExitGuard& operator=(HandshakeExitGuard&&) = delete;

            ~HandshakeExitGuard() noexcept {
                if (!committed && self.state_ == ConnectionState::HANDSHAKING) {
                    self.state_ = ConnectionState::FAILED;
                }
            }

            OpenSslQuicConnection& self;
            bool committed{false};
        };

        const ActiveOpGuard handshake_guard{*this};
        HandshakeExitGuard exit_guard{*this};
        if (auto handshaken = co_await drive_handshake(peer); !handshaken) {
            co_return std::unexpected(handshaken.error());
        }
        if (state_ == ConnectionState::CLOSING || state_ == ConnectionState::FAILED) {
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
        state_ = ConnectionState::ESTABLISHED;
        exit_guard.committed = true;
        // Re-check after entering ESTABLISHED because handshake calls
        // SSL_handle_events() while still in HANDSHAKING.
        if (!check_connected()) {
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
    }
    if (logging::level_enabled(spdlog::level::debug)) {
        const auto alpn = selected_alpn();
        SPDLOG_DEBUG("QUIC session established with {} via {} using {}, ALPN {}", peer_label(), address_.to_string(),
                     SSL_get_version(transport_.ssl()), alpn.empty() ? "none" : alpn);
    }
    co_return {};
}

std::unique_ptr<QuicStream> OpenSslQuicConnection::wrap_stream(detail::SslPtr raw_stream, const bool is_local) {
    assert(raw_stream != nullptr);
    const std::uint64_t stream_id = SSL_get_stream_id(raw_stream.get());
    const int raw_type = SSL_get_stream_type(raw_stream.get());
    const QuicStreamType type = raw_type == SSL_STREAM_TYPE_BIDI ? QuicStreamType::BIDI : QuicStreamType::UNI;
    return std::make_unique<OpenSslQuicStream>(quic::detail::StreamPasskey{}, *this, std::move(raw_stream), stream_id,
                                               type, is_local);
}

coro::Task<std::expected<std::unique_ptr<QuicStream>, QuicStreamError>> OpenSslQuicConnection::open_stream(
    const QuicStreamType type) {
    co_await coro::checkpoint();
    if (!check_connected()) {
        co_return std::unexpected(connection_failed_error());
    }

    const ActiveOpGuard active_guard{*this};
    std::uint64_t flags = type == QuicStreamType::UNI ? SSL_STREAM_FLAG_UNI : 0U;
#ifdef SSL_STREAM_FLAG_NO_BLOCK
    flags |= SSL_STREAM_FLAG_NO_BLOCK;
#endif
    const bool is_uni = type == QuicStreamType::UNI;
    bool refreshed_events = false;

    for (;;) {
        co_await coro::checkpoint();
        if (!check_connected()) {
            co_return std::unexpected(connection_failed_error());
        }
        ERR_clear_error();
        detail::SslPtr raw_stream{SSL_new_stream(transport_.ssl(), flags)};
        if (raw_stream) {
            co_return wrap_stream(std::move(raw_stream), /*is_local=*/true);
        }

        const unsigned long ssl_err = ERR_peek_last_error();
        std::optional<std::uint64_t> conn_app_code;
        const bool conn_closed = quic::query_conn_closed(transport_.ssl(), conn_app_code);
        const bool stream_limited = quic::is_stream_count_limited(transport_.ssl(), conn_closed, ssl_err, is_uni);
        if (!stream_limited) {
            fail_connection();
        }
        quic::detail::clear_or_trace_ssl_error("QUIC SSL_new_stream");
        if (!stream_limited) {
            co_return std::unexpected(QuicStreamError::connection_failed(conn_app_code));
        }

        // Flush any already-arrived MAX_STREAMS frame once before parking.
        // Using drive_events() wakes siblings so drained datagrams are not lost.
        if (!refreshed_events) {
            refreshed_events = true;
            drive_events();
            continue;
        }

        if (auto waited = co_await wait_for_io(); !waited) {
            const QuicStreamError err = connection_failed_error();
            fail_connection();
            co_return std::unexpected(err);
        }
    }
}

coro::Task<std::expected<std::unique_ptr<QuicStream>, QuicStreamError>> OpenSslQuicConnection::accept_stream() {
    co_await coro::checkpoint();
    if (quic_options_.incoming_streams != QuicIncomingStreamPolicy::ACCEPT) {
        co_return std::unexpected(QuicStreamError::incoming_streams_disabled());
    }
    if (!check_connected()) {
        co_return std::unexpected(connection_failed_error());
    }

    const ActiveOpGuard active_guard{*this};
    for (;;) {
        co_await coro::checkpoint();
        if (!check_connected()) {
            co_return std::unexpected(connection_failed_error());
        }
        ERR_clear_error();
        detail::SslPtr raw_stream{SSL_accept_stream(transport_.ssl(), SSL_ACCEPT_STREAM_NO_BLOCK)};
        if (raw_stream) {
            co_return wrap_stream(std::move(raw_stream), /*is_local=*/false);
        }

        const unsigned long ssl_err = ERR_peek_last_error();
        const auto classified = quic::classify_accept_stream_failure(transport_.ssl(), ssl_err);
        if (classified.has_value()) {
            quic::detail::clear_or_trace_ssl_error("QUIC SSL_accept_stream");
            if (classified->code() == QuicStreamErrorCode::CONNECTION_FAILED) {
                fail_connection();
            }
            co_return std::unexpected(*classified);
        }
        ERR_clear_error();

        if (auto waited = co_await wait_for_io(); !waited) {
            const QuicStreamError err = connection_failed_error();
            fail_connection();
            co_return std::unexpected(err);
        }
    }
}

std::optional<std::uint64_t> OpenSslQuicConnection::close_app_error() const noexcept {
    std::optional<std::uint64_t> app_code = last_close_app_error_;
    if (!app_code.has_value() && transport_) {
        [[maybe_unused]] const bool closed = quic::query_conn_closed(transport_.ssl(), app_code);
    }
    return app_code;
}

QuicStreamError OpenSslQuicConnection::connection_failed_error(
    const std::optional<std::uint64_t> stream_id) const noexcept {
    return QuicStreamError::connection_failed(close_app_error(), stream_id);
}

QuicStreamError OpenSslQuicConnection::classify_stream_failure(ssl_st* stream, const quic::StreamDirection dir,
                                                               const std::uint64_t stream_id) const noexcept {
    return quic::classify_stream_failure(transport_.ssl(), stream, dir, stream_id);
}

QuicStreamError OpenSslQuicConnection::classify_conclude_failure(ssl_st* stream,
                                                                 const std::uint64_t stream_id) const noexcept {
    return quic::classify_conclude_failure(transport_.ssl(), stream, stream_id);
}

void OpenSslQuicConnection::close() noexcept {
    ++close_epoch_;
    if (active_ops_ > 0) {
        if (state_ == ConnectionState::ESTABLISHED || state_ == ConnectionState::HANDSHAKING) {
            state_ = ConnectionState::CLOSING;
        }
        registry_.notify_connection_failed(last_close_app_error_);
        io_pump_.wake_all();
        return;
    }
    if (state_ == ConnectionState::FAILED && !transport_) {
        if (registry_.stale_failed_count() == 0) {
            state_ = ConnectionState::CLOSED;
        }
        return;
    }
    teardown_now();
}

bool OpenSslQuicConnection::connected() const noexcept {
    assert(state_ != ConnectionState::ESTABLISHED || static_cast<bool>(transport_));
    if (state_ != ConnectionState::ESTABLISHED || !transport_) {
        return false;
    }
    std::optional<std::uint64_t> app_code;
    return !quic::query_conn_closed(transport_.ssl(), app_code);
}

std::string_view OpenSslQuicConnection::selected_alpn() const noexcept {
    if (!connected() || !transport_) {
        return {};
    }
    const unsigned char* data = nullptr;
    unsigned int len = 0;
    SSL_get0_alpn_selected(transport_.ssl(), &data, &len);
    if (data == nullptr || len == 0) {
        return {};
    }
    return {reinterpret_cast<const char*>(data), len};
}

std::size_t OpenSslQuicConnection::pending_incoming_stream_count() const noexcept {
    if (!connected() || !transport_) {
        return 0;
    }
    return SSL_get_accept_stream_queue_len(transport_.ssl());
}

std::optional<std::uint64_t> OpenSslQuicConnection::available_streams(
    [[maybe_unused]] const QuicStreamType type) const noexcept {
    if (!connected() || !transport_) {
        return std::nullopt;
    }
#if defined(SSL_VALUE_QUIC_STREAM_BIDI_LOCAL_AVAIL) && defined(SSL_VALUE_QUIC_STREAM_UNI_LOCAL_AVAIL)
    std::uint64_t avail = 0;
    const int ok = type == QuicStreamType::UNI ? SSL_get_quic_stream_uni_local_avail(transport_.ssl(), &avail)
                                               : SSL_get_quic_stream_bidi_local_avail(transport_.ssl(), &avail);
    if (ok == 1) {
        return avail;
    }
#endif
    return std::nullopt;
}

}  // namespace net
