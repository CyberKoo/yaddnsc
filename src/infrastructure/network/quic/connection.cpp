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
#include <ranges>
#include <string>
#include <string_view>
#include <utility>

#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>

#include "coro/cancelled.h"
#include "coro/checkpoint.hpp"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/address/socket_addr.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/quic/detail/openssl_access.h"
#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/quic/stream.h"
#include "infrastructure/network/tls/detail/ssl_util.h"
#include "infrastructure/network/tls/openssl_error.hpp"
#include "infrastructure/network/tls/session_config.h"
#include "infrastructure/network/transport/socket_ops.h"

namespace net {
namespace {

struct BioAddrDeleter {
    static void operator()(BIO_ADDR* addr) noexcept { BIO_ADDR_free(addr); }
};

using BioAddrPtr = std::unique_ptr<BIO_ADDR, BioAddrDeleter>;

[[nodiscard]] BioAddrPtr to_bio_addr(const SocketAddr& addr) noexcept {
    BioAddrPtr out{BIO_ADDR_new()};
    if (!out) {
        return nullptr;
    }
    if (addr.family() == AF_INET) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(addr.raw());
        if (BIO_ADDR_rawmake(out.get(), AF_INET, &sin->sin_addr, sizeof(sin->sin_addr), sin->sin_port) != 1) {
            return nullptr;
        }
        return out;
    }
    if (addr.family() == AF_INET6) {
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(addr.raw());
        if (BIO_ADDR_rawmake(out.get(), AF_INET6, &sin6->sin6_addr, sizeof(sin6->sin6_addr), sin6->sin6_port) != 1) {
            return nullptr;
        }
        return out;
    }
    return nullptr;
}

}  // namespace

OpenSslQuicConnection::OpenSslQuicConnection(domain::InetAddress address, const std::uint16_t port,
                                             std::shared_ptr<const QuicContext> context, ConnectOptions options,
                                             TlsOptions tls_options, QuicOptions quic_options)
    : address_(address), port_(port), connect_options_(std::move(options)), tls_options_(std::move(tls_options)),
      quic_options_(std::move(quic_options)), context_(std::move(context)) {}

OpenSslQuicConnection::~OpenSslQuicConnection() noexcept {
    assert(live_streams_ == 0 && "QuicConnection destroyed while QuicStream instances are still alive");
    assert(active_ops_ == 0 && pending_connects_ == 0 &&
           "QuicConnection destroyed while connection operations are still in progress");
    if (live_streams_ > 0 || active_ops_ > 0 || pending_connects_ > 0) {
        std::terminate();
    }
    close();
    assert(streams_.empty() && stale_failed_streams_ == 0);
}

std::string OpenSslQuicConnection::peer_label() const {
    return detail::format_peer_label(tls_options_, address_, port_);
}

bool OpenSslQuicConnection::is_connection_usable(const void* context) noexcept {
    const auto* self = static_cast<const OpenSslQuicConnection*>(context);
    if (!self->conn_ || !self->fd_) {
        return false;
    }
    if (self->state_ == ConnectionState::ESTABLISHED) {
        return self->connected();
    }
    return self->state_ == ConnectionState::HANDSHAKING;
}

std::expected<void, IoError> OpenSslQuicConnection::open_and_prepare() {
    if (context_ == nullptr) {
        SPDLOG_DEBUG("QUIC connection has no trust context (build one with QuicContext::create_from)");
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }

    auto opened = detail::open_udp_socket(address_.get_family());
    if (!opened) {
        return std::unexpected(opened.error());
    }
    fd_ = std::move(*opened);

    if (connect_options_.interface && !connect_options_.interface->empty()) {
        if (auto bound = detail::bind_to_interface(fd_.get(), *connect_options_.interface); !bound) {
            return std::unexpected(bound.error());
        }
    }

    if (auto connected_udp = detail::connect_udp_socket(fd_.get(), address_, port_); !connected_udp) {
        return std::unexpected(connected_udp.error());
    }

    const auto peer = SocketAddr::from_inet(address_, port_);
    if (!peer) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    const BioAddrPtr peer_bio_addr = to_bio_addr(*peer);
    if (!peer_bio_addr) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }

    detail::SslPtr ssl = detail::QuicOpenSslAccess::create_ssl(*context_);
    if (!ssl) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("QUIC SSL_new failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }

    BIO* bio = BIO_new_dgram(fd_.get(), BIO_NOCLOSE);
    if (bio == nullptr) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("QUIC BIO_new_dgram failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    SSL_set_bio(ssl.get(), bio, bio);

    if (SSL_set1_initial_peer_addr(ssl.get(), peer_bio_addr.get()) != 1) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_set1_initial_peer_addr failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (SSL_set_blocking_mode(ssl.get(), 0) != 1) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_set_blocking_mode failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (SSL_set_default_stream_mode(ssl.get(), SSL_DEFAULT_STREAM_MODE_NONE) != 1) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_set_default_stream_mode failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    const int incoming_policy = quic_options_.incoming_streams == QuicIncomingStreamPolicy::ACCEPT
                                    ? SSL_INCOMING_STREAM_POLICY_ACCEPT
                                    : SSL_INCOMING_STREAM_POLICY_REJECT;
    if (SSL_set_incoming_stream_policy(ssl.get(), incoming_policy, quic_options_.incoming_stream_reject_code) != 1) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_set_incoming_stream_policy failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
#ifdef SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT
    if (SSL_set_event_handling_mode(ssl.get(), SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT) != 1) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_set_event_handling_mode failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
#endif
    if (auto identified = detail::apply_verification_identity(ssl.get(), SSL_get0_param(ssl.get()),
                                                              detail::verification_identity(tls_options_, address_));
        !identified) {
        return identified;
    }
    if (auto offered = detail::apply_alpn(ssl.get(), tls_options_.alpn_proto); !offered) {
        return offered;
    }

    last_close_app_error_.reset();
    conn_ = std::move(ssl);
    state_ = ConnectionState::HANDSHAKING;
    return {};
}

void OpenSslQuicConnection::drive_events() noexcept {
    if (!conn_) {
        return;
    }
    SSL_handle_events(conn_.get());
    if (observe_connection_closed()) {
        return;
    }
    io_pump_.wake_all();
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

void OpenSslQuicConnection::notify_streams_connection_failed(
    const std::optional<std::uint64_t> app_error_code) noexcept {
    for (OpenSslQuicStream* stream : streams_ | std::views::values) {
        stream->on_connection_failed(app_error_code);
    }
}

void OpenSslQuicConnection::on_stream_destroyed() noexcept {
    assert(live_streams_ > 0);
    --live_streams_;
}

void OpenSslQuicConnection::unregister_stream(const std::uint64_t id, OpenSslQuicStream* stream) noexcept {
    const auto it = streams_.find(id);
    if (it != streams_.end() && it->second == stream) {
        streams_.erase(it);
    }
}

void OpenSslQuicConnection::release_stale_failed_stream() noexcept {
    assert(stale_failed_streams_ > 0);
    --stale_failed_streams_;
    if (stale_failed_streams_ == 0 && active_ops_ == 0 && !conn_ && !fd_ && state_ == ConnectionState::FAILED) {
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
    notify_streams_connection_failed(last_close_app_error_);
    io_pump_.wake_all();
    if (active_ops_ == 0) {
        teardown_now();
    }
}

bool OpenSslQuicConnection::observe_connection_closed() noexcept {
    if (!conn_) {
        return false;
    }
    if (state_ == ConnectionState::FAILED) {
        // Backfill a late peer application close code while conn_ is still
        // live, without re-notifying streams.
        if (!last_close_app_error_.has_value()) {
            std::optional<std::uint64_t> app_code;
            if (quic::query_conn_closed(conn_.get(), app_code) && app_code.has_value()) {
                last_close_app_error_ = app_code;
            }
        }
        return false;
    }
    if (state_ != ConnectionState::ESTABLISHED) {
        return false;
    }
    std::optional<std::uint64_t> app_code;
    if (!quic::query_conn_closed(conn_.get(), app_code)) {
        return false;
    }
    mark_connection_failed(app_code);
    return true;
}

bool OpenSslQuicConnection::check_connected() noexcept {
    assert(state_ != ConnectionState::ESTABLISHED || (conn_ != nullptr && fd_));
    if (state_ == ConnectionState::FAILED) {
        [[maybe_unused]] const bool observed = observe_connection_closed();
        return false;
    }
    if (state_ != ConnectionState::ESTABLISHED || !conn_ || !fd_) {
        return false;
    }
    return !observe_connection_closed();
}

void OpenSslQuicConnection::fail_connection() noexcept {
    std::optional<std::uint64_t> app_code;
    if (conn_) {
        [[maybe_unused]] const bool closed = quic::query_conn_closed(conn_.get(), app_code);
    }
    mark_connection_failed(app_code);
}

void OpenSslQuicConnection::teardown_now() noexcept {
    // Cancel active poll/waiters before freeing stream SSLs, connection SSL, and UDP fd.
    io_pump_.reset();

    const bool mark_stale_failed = state_ == ConnectionState::FAILED;
    auto active_streams = std::move(streams_);
    streams_.clear();
    for (OpenSslQuicStream* stream : active_streams | std::views::values) {
        stream->on_connection_teardown(last_close_app_error_, mark_stale_failed);
        if (stream->counted_as_stale_failed_) {
            ++stale_failed_streams_;
        }
    }

    if (conn_ && (state_ == ConnectionState::ESTABLISHED || state_ == ConnectionState::CLOSING)) {
        const SSL_SHUTDOWN_EX_ARGS shutdown_args{.quic_error_code = quic_options_.app_errors.graceful_close,
                                                 .quic_reason = nullptr};
        std::uint64_t flags = SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_BLOCK;
#ifdef SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH
        flags |= SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH;
#endif
        if (SSL_shutdown_ex(conn_.get(), flags, &shutdown_args, sizeof(shutdown_args)) != 1) {
            ERR_clear_error();
        }
        SSL_handle_events(conn_.get());
    }
    if (mark_stale_failed && stale_failed_streams_ > 0) {
        state_ = ConnectionState::FAILED;
    } else {
        state_ = ConnectionState::CLOSED;
    }
    // Free SSL before closing the UDP socket it borrows via BIO_NOCLOSE.
    conn_.reset();
    fd_.reset();
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::wait_for_io() {
    auto waited = co_await io_pump_.wait(conn_.get(), fd_.get(), &OpenSslQuicConnection::is_connection_usable, this);
    // Defensive guard: is_connection_usable() normally catches already-closed
    // ESTABLISHED connections inside io_pump_.wait().
    if (waited && observe_connection_closed()) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    co_return waited;
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::handshake() {
    co_await coro::checkpoint();
    for (;;) {
        ERR_clear_error();
        const int result = SSL_connect(conn_.get());
        if (result == 1) {
            SSL_handle_events(conn_.get());
            co_return {};
        }
        switch (detail::classify_ssl_error(SSL_get_error(conn_.get(), result))) {
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                SSL_handle_events(conn_.get());
                if (auto waited = co_await wait_for_io(); !waited) {
                    co_return std::unexpected(waited.error());
                }
                break;
            case detail::SslWaitAction::END_OF_STREAM:
            case detail::SslWaitAction::FAILED:
                if (logging::level_enabled(spdlog::level::debug)) {
                    SPDLOG_DEBUG(R"(QUIC handshake failed for "{}": {})", peer_label(), detail::ssl_errors());
                } else {
                    ERR_clear_error();
                }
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
    if (active_ops_ > 0 || (state_ == ConnectionState::FAILED && (!streams_.empty() || stale_failed_streams_ > 0))) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    teardown_now();

    if (auto prepared = open_and_prepare(); !prepared) {
        teardown_now();
        co_return std::unexpected(prepared.error());
    }

    {
        const ActiveOpGuard handshake_guard{*this};
        try {
            if (auto handshaken = co_await handshake(); !handshaken) {
                if (state_ != ConnectionState::CLOSING) {
                    state_ = ConnectionState::FAILED;
                }
                co_return std::unexpected(handshaken.error());
            }
        } catch (const coro::Cancelled&) {
            if (state_ != ConnectionState::CLOSING) {
                state_ = ConnectionState::FAILED;
            }
            throw;
        }
        if (state_ == ConnectionState::CLOSING || state_ == ConnectionState::FAILED) {
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
        state_ = ConnectionState::ESTABLISHED;
        // Re-check after entering ESTABLISHED because handshake() calls
        // SSL_handle_events() while still in HANDSHAKING.
        if (!check_connected()) {
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
    }
    if (logging::level_enabled(spdlog::level::trace)) {
        SPDLOG_TRACE(R"(QUIC session established with "{}" ({}))", peer_label(), SSL_get_version(conn_.get()));
    }
    co_return {};
}

std::unique_ptr<QuicStream> OpenSslQuicConnection::wrap_stream(detail::SslPtr raw_stream, const bool is_local) {
    assert(raw_stream != nullptr);
    const std::uint64_t stream_id = SSL_get_stream_id(raw_stream.get());
    const int raw_type = SSL_get_stream_type(raw_stream.get());
    const QuicStreamType type = raw_type == SSL_STREAM_TYPE_BIDI ? QuicStreamType::BIDI : QuicStreamType::UNI;
    auto stream = std::make_unique<OpenSslQuicStream>(*this, std::move(raw_stream), stream_id, type, is_local);
    streams_.emplace(stream_id, stream.get());
    stream->mark_registered();
    return stream;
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
        detail::SslPtr raw_stream{SSL_new_stream(conn_.get(), flags)};
        if (raw_stream) {
            co_return wrap_stream(std::move(raw_stream), /*is_local=*/true);
        }

        const unsigned long ssl_err = ERR_peek_last_error();
        std::optional<std::uint64_t> conn_app_code;
        const bool conn_closed = quic::query_conn_closed(conn_.get(), conn_app_code);
        const bool stream_limited = quic::is_stream_count_limited(conn_.get(), conn_closed, ssl_err, is_uni);
        if (!stream_limited) {
            fail_connection();
        }
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
        if (logging::level_enabled(spdlog::level::trace)) {
            SPDLOG_TRACE("QUIC SSL_new_stream failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
#else
        ERR_clear_error();
#endif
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
        detail::SslPtr raw_stream{SSL_accept_stream(conn_.get(), SSL_ACCEPT_STREAM_NO_BLOCK)};
        if (raw_stream) {
            co_return wrap_stream(std::move(raw_stream), /*is_local=*/false);
        }

        const unsigned long ssl_err = ERR_peek_last_error();
        const auto classified = quic::classify_accept_stream_failure(conn_.get(), ssl_err);
        if (classified.has_value()) {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
            if (logging::level_enabled(spdlog::level::trace)) {
                SPDLOG_TRACE("QUIC SSL_accept_stream failed: {}", detail::ssl_errors());
            } else {
                ERR_clear_error();
            }
#else
            ERR_clear_error();
#endif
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

QuicStreamError OpenSslQuicConnection::connection_failed_error(
    const std::optional<std::uint64_t> stream_id) const noexcept {
    std::optional<std::uint64_t> conn_app_code = last_close_app_error_;
    if (!conn_app_code.has_value() && conn_) {
        [[maybe_unused]] const bool closed = quic::query_conn_closed(conn_.get(), conn_app_code);
    }
    return QuicStreamError::connection_failed(conn_app_code, stream_id);
}

void OpenSslQuicConnection::close() noexcept {
    ++close_epoch_;
    if (active_ops_ > 0) {
        if (state_ == ConnectionState::ESTABLISHED || state_ == ConnectionState::HANDSHAKING) {
            state_ = ConnectionState::CLOSING;
        }
        notify_streams_connection_failed(last_close_app_error_);
        io_pump_.wake_all();
        return;
    }
    if (state_ == ConnectionState::FAILED && !conn_ && !fd_) {
        if (stale_failed_streams_ == 0) {
            state_ = ConnectionState::CLOSED;
        }
        return;
    }
    teardown_now();
}

bool OpenSslQuicConnection::connected() const noexcept {
    assert(state_ != ConnectionState::ESTABLISHED || (conn_ != nullptr && fd_));
    if (state_ != ConnectionState::ESTABLISHED || !conn_ || !fd_) {
        return false;
    }
    std::optional<std::uint64_t> app_code;
    return !quic::query_conn_closed(conn_.get(), app_code);
}

std::string_view OpenSslQuicConnection::selected_alpn() const noexcept {
    if (!connected() || !conn_) {
        return {};
    }
    const unsigned char* data = nullptr;
    unsigned int len = 0;
    SSL_get0_alpn_selected(conn_.get(), &data, &len);
    if (data == nullptr || len == 0) {
        return {};
    }
    return {reinterpret_cast<const char*>(data), len};
}

std::size_t OpenSslQuicConnection::pending_incoming_stream_count() const noexcept {
    if (!connected() || !conn_) {
        return 0;
    }
    return SSL_get_accept_stream_queue_len(conn_.get());
}

std::optional<std::uint64_t> OpenSslQuicConnection::available_streams(
    [[maybe_unused]] const QuicStreamType type) const noexcept {
    if (!connected() || !conn_) {
        return std::nullopt;
    }
#if defined(SSL_VALUE_QUIC_STREAM_BIDI_LOCAL_AVAIL) && defined(SSL_VALUE_QUIC_STREAM_UNI_LOCAL_AVAIL)
    std::uint64_t avail = 0;
    const int ok = type == QuicStreamType::UNI ? SSL_get_quic_stream_uni_local_avail(conn_.get(), &avail)
                                               : SSL_get_quic_stream_bidi_local_avail(conn_.get(), &avail);
    if (ok == 1) {
        return avail;
    }
#endif
    return std::nullopt;
}

}  // namespace net
