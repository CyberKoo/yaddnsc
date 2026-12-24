//
// net — OpenSslQuicConnection implementation (OpenSSL >= 3.2 QUIC client).
//

#include "connection.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/sslerr.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "coro/cancelled.h"
#include "coro/checkpoint.hpp"
#include "coro/fd_wait.hpp"
#include "coro/scope.hpp"
#include "coro/sleep.hpp"
#include "coro/time.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/address/socket_addr.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/tls/openssl_error.hpp"
#include "infrastructure/network/tls/session_config.h"
#include "infrastructure/network/transport/socket_ops.h"

namespace net {
namespace {

struct BioAddrDeleter {
    void operator()(BIO_ADDR* addr) const noexcept { BIO_ADDR_free(addr); }
};

using BioAddrPtr = std::unique_ptr<BIO_ADDR, BioAddrDeleter>;

/// Build an OpenSSL BIO_ADDR from a validated SocketAddr (IPv4 or IPv6).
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

[[nodiscard]] coro::Task<std::error_code> wait_fd_direction(const int fd, const bool write) {
    if (write) {
        co_return co_await coro::wait_writable(fd);
    }
    co_return co_await coro::wait_readable(fd);
}

enum class SslIoAction { WAIT_IO, ZERO_RETURN, FAILED };

enum class StreamDirection { READ, WRITE };

[[nodiscard]] SslIoAction classify_ssl_error(const int ssl_error) noexcept {
    switch (ssl_error) {
        case SSL_ERROR_WANT_READ:
        case SSL_ERROR_WANT_WRITE:
            return SslIoAction::WAIT_IO;
        case SSL_ERROR_ZERO_RETURN:
            return SslIoAction::ZERO_RETURN;
        default:
            return SslIoAction::FAILED;
    }
}

/// Return true if the QUIC connection has terminated. When the peer closed it
/// with an application-level CONNECTION_CLOSE frame, populate @p app_error_code.
[[nodiscard]] bool query_conn_closed(SSL* conn, std::optional<std::uint64_t>& app_error_code) noexcept {
    app_error_code.reset();
    if (conn == nullptr) {
        return true;
    }
    SSL_CONN_CLOSE_INFO close_info{};
    if (SSL_get_conn_close_info(conn, &close_info, sizeof(close_info)) != 1) {
        return false;
    }
    constexpr std::uint32_t NON_PEER_APP_FLAGS = SSL_CONN_CLOSE_FLAG_TRANSPORT | SSL_CONN_CLOSE_FLAG_LOCAL;
    if ((close_info.flags & NON_PEER_APP_FLAGS) == 0U) {
        app_error_code = close_info.error_code;
    }
    return true;
}

struct StreamFailureClassification {
    QuicStreamError error{QuicStreamError::connection_failed()};
    bool send_side_open{false};
};

/// Distinguish a peer-initiated single-stream reset (RESET_STREAM / STOP_SENDING)
/// from a connection-level failure so healthy sibling streams stay alive.
[[nodiscard]] StreamFailureClassification classify_stream_failure(SSL* conn, SSL* stream,
                                                                  const StreamDirection dir) noexcept {
    std::optional<std::uint64_t> conn_app_code;
    if (query_conn_closed(conn, conn_app_code)) {
        return {.error = QuicStreamError::connection_failed(conn_app_code)};
    }

    if (dir == StreamDirection::READ) {
        // Only query the receive side after send-side FIN: OpenSSL's
        // SSL_get_stream_write_state() can dereference retired send state.
        const int read_state = SSL_get_stream_read_state(stream);
        if (read_state == SSL_STREAM_STATE_CONN_CLOSED) {
            return {.error = QuicStreamError::connection_failed(conn_app_code)};
        }
        if (read_state == SSL_STREAM_STATE_RESET_REMOTE) {
            std::uint64_t app_code = 0;
            if (SSL_get_stream_read_error_code(stream, &app_code) == 1) {
                return {.error = QuicStreamError::stream_reset(app_code)};
            }
            return {.error = QuicStreamError::stream_reset()};
        }
        return {.error = QuicStreamError::connection_failed()};
    }

    const int write_state = SSL_get_stream_write_state(stream);
    if (write_state == SSL_STREAM_STATE_CONN_CLOSED) {
        return {.error = QuicStreamError::connection_failed(conn_app_code)};
    }
    if (write_state == SSL_STREAM_STATE_RESET_REMOTE) {
        std::uint64_t app_code = 0;
        if (SSL_get_stream_write_error_code(stream, &app_code) == 1) {
            return {.error = QuicStreamError::stream_reset(app_code)};
        }
        return {.error = QuicStreamError::stream_reset()};
    }

    const int read_state = SSL_get_stream_read_state(stream);
    if (read_state == SSL_STREAM_STATE_CONN_CLOSED) {
        return {.error = QuicStreamError::connection_failed(conn_app_code)};
    }
    if (read_state == SSL_STREAM_STATE_RESET_REMOTE) {
        std::uint64_t app_code = 0;
        if (SSL_get_stream_read_error_code(stream, &app_code) == 1) {
            return {.error = QuicStreamError::stream_reset(app_code),
                    .send_side_open = write_state == SSL_STREAM_STATE_OK};
        }
        return {.error = QuicStreamError::stream_reset(), .send_side_open = write_state == SSL_STREAM_STATE_OK};
    }

    return {.error = QuicStreamError::connection_failed()};
}

void reset_stream_send_side(SSL* stream, const std::uint64_t error_code) noexcept {
    const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = error_code};
    if (SSL_stream_reset(stream, &reset_args, sizeof(reset_args)) != 1) {
        // Clear any thread-local OpenSSL error (such as SSL_R_STREAM_FINISHED)
        // so a subsequent SSL_get_error() on a sibling stream never observes it.
        ERR_clear_error();
    }
}

}  // namespace

void OpenSslQuicConnection::SslDeleter::operator()(SSL* ssl) const noexcept {
    SSL_free(ssl);
}

OpenSslQuicConnection::OpenSslQuicConnection(domain::InetAddress address, const std::uint16_t port,
                                             std::shared_ptr<const QuicContext> context, ConnectOptions options,
                                             TlsOptions tls_options, const QuicAppErrorCodes app_errors)
    : address_(address), port_(port), connect_options_(std::move(options)), tls_options_(std::move(tls_options)),
      app_errors_(app_errors), alpn_proto_(tls_options_.alpn_proto.begin(), tls_options_.alpn_proto.end()),
      context_(std::move(context)) {}

OpenSslQuicConnection::~OpenSslQuicConnection() noexcept {
    close();
}

std::string OpenSslQuicConnection::peer_label() const {
    const std::string host = tls_options_.sni_hostname.value_or(address_.to_string());
    return host + ':' + std::to_string(port_);
}

std::expected<void, IoError> OpenSslQuicConnection::open_and_prepare() {
    if (context_ == nullptr) {
        SPDLOG_ERROR("QUIC connection has no trust context (build one with QuicContext::create_from)");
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

    SslPtr ssl{context_->create_ssl()};
    if (!ssl) {
        SPDLOG_ERROR("QUIC SSL_new failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }

    BIO* bio = BIO_new_dgram(fd_.get(), BIO_NOCLOSE);
    if (bio == nullptr) {
        SPDLOG_ERROR("QUIC BIO_new_dgram failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    // BIO ownership transfers to SSL.
    SSL_set_bio(ssl.get(), bio, bio);

    if (SSL_set1_initial_peer_addr(ssl.get(), peer_bio_addr.get()) != 1) {
        SPDLOG_ERROR("SSL_set1_initial_peer_addr failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (SSL_set_blocking_mode(ssl.get(), 0) != 1) {
        SPDLOG_ERROR("SSL_set_blocking_mode failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    // DoQ opens one fresh bidirectional stream per query rather than using a default stream.
    if (SSL_set_default_stream_mode(ssl.get(), SSL_DEFAULT_STREAM_MODE_NONE) != 1) {
        SPDLOG_ERROR("SSL_set_default_stream_mode failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (auto identified = detail::apply_verification_identity(ssl.get(), SSL_get0_param(ssl.get()),
                                                              detail::verification_identity(tls_options_, address_));
        !identified) {
        return identified;
    }
    if (auto offered = detail::apply_alpn(ssl.get(), alpn_proto_); !offered) {
        return offered;
    }

    conn_ = std::move(ssl);
    state_ = ConnectionState::HANDSHAKING;
    return {};
}

void OpenSslQuicConnection::drive_events() noexcept {
    if (!conn_) {
        return;
    }
    SSL_handle_events(conn_.get());
    // Sibling streams parked in wait_for_io() or pump_io() must re-try their
    // SSL_* call because SSL_handle_events() may have drained their datagrams.
    wake_all_io();
}

void OpenSslQuicConnection::wake_all_io() noexcept {
    notify_all_waiters();
    if (pump_scope_ != nullptr) {
        pump_scope_->cancel();
    }
}

void OpenSslQuicConnection::notify_all_waiters() noexcept {
    // Move waiters out first so a notified coroutine cannot mutate while we iterate.
    auto waiters = std::move(io_waiters_);
    io_waiters_.clear();
    for (coro::Notification* waiter : waiters) {
        waiter->notify();
    }
}

void OpenSslQuicConnection::finish_stream() noexcept {
    assert(active_streams_ > 0);
    --active_streams_;
    if (active_streams_ == 0 && (state_ == ConnectionState::CLOSING || state_ == ConnectionState::FAILED)) {
        teardown_now();
    }
}

void OpenSslQuicConnection::fail_connection() noexcept {
    if (state_ == ConnectionState::ESTABLISHED || state_ == ConnectionState::CLOSING) {
        state_ = ConnectionState::FAILED;
    }
    wake_all_io();
}

void OpenSslQuicConnection::teardown_now() noexcept {
    io_pump_active_ = false;
    if (conn_ && (state_ == ConnectionState::ESTABLISHED || state_ == ConnectionState::CLOSING)) {
        // Close gracefully with the caller's application error code without blocking the loop.
        const SSL_SHUTDOWN_EX_ARGS shutdown_args{.quic_error_code = app_errors_.graceful_close, .quic_reason = nullptr};
        if (SSL_shutdown_ex(conn_.get(), SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_BLOCK, &shutdown_args,
                            sizeof(shutdown_args)) != 1) {
            ERR_clear_error();
        }
        SSL_handle_events(conn_.get());
    }
    state_ = ConnectionState::CLOSED;
    // Free SSL before closing the UDP socket it borrows via BIO_NOCLOSE.
    conn_.reset();
    fd_.reset();
    wake_all_io();
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::pump_io() {
    assert(conn_ != nullptr && fd_);
    // Inspect readiness and event timeout before calling SSL_handle_events():
    // draining the UDP socket right before wait_readable() would consume data
    // for the caller's stream and then sleep until the connection idle timeout.
    const bool want_write = SSL_net_write_desired(conn_.get()) != 0;
    const bool want_read = SSL_net_read_desired(conn_.get()) != 0;
    timeval tv{};
    int is_infinite = 0;
    if (SSL_get_event_timeout(conn_.get(), &tv, &is_infinite) != 1) {
        ERR_clear_error();
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }

    struct PumpScopeGuard {
        OpenSslQuicConnection& self;

        PumpScopeGuard(OpenSslQuicConnection& connection, coro::CancelScope& scope) noexcept : self(connection) {
            self.pump_scope_ = &scope;
        }

        PumpScopeGuard(const PumpScopeGuard&) = delete;
        PumpScopeGuard& operator=(const PumpScopeGuard&) = delete;

        ~PumpScopeGuard() noexcept { self.pump_scope_ = nullptr; }
    };

    const auto scoped =
        co_await coro::with_cancel_scope([this, want_write, want_read, tv, is_infinite](
                                             coro::CancelScope& scope) -> coro::Task<std::expected<void, IoError>> {
            const PumpScopeGuard scope_guard{*this, scope};
            if (is_infinite == 0) {
                const auto timeout = std::chrono::seconds{tv.tv_sec} + std::chrono::microseconds{tv.tv_usec};
                if (timeout <= std::chrono::microseconds::zero()) {
                    // Timer already due: yield to the loop so sibling coroutines
                    // cannot be starved if the timer stays zero.
                    co_await coro::sleep_for(coro::Duration::zero());
                    co_return std::expected<void, IoError>{};
                }
                if (want_write || want_read) {
                    const auto outcome = co_await coro::with_timeout(
                        timeout, [fd = fd_.get(), want_write]() { return wait_fd_direction(fd, want_write); });
                    if (!outcome.timed_out && *outcome) {
                        SPDLOG_DEBUG("QUIC fd wait failed: {}", outcome->message());
                        co_return std::unexpected(IoError::CONNECTION_FAILED);
                    }
                    co_return std::expected<void, IoError>{};
                }
                co_await coro::sleep_for(timeout);
                co_return std::expected<void, IoError>{};
            }

            if (want_write || want_read) {
                const std::error_code wait = co_await wait_fd_direction(fd_.get(), want_write);
                if (wait) {
                    SPDLOG_DEBUG("QUIC fd wait failed: {}", wait.message());
                    co_return std::unexpected(IoError::CONNECTION_FAILED);
                }
                co_return std::expected<void, IoError>{};
            }

            co_return std::unexpected(IoError::CONNECTION_FAILED);
        });

    if (scoped.cancelled) {
        // drive_events() already ran SSL_handle_events() and cancelled only this local pump scope.
        co_return std::expected<void, IoError>{};
    }
    if (!*scoped) {
        co_return std::unexpected(scoped->error());
    }
    SSL_handle_events(conn_.get());
    co_return std::expected<void, IoError>{};
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::wait_for_io() {
    // Do not yield before becoming the pump or joining io_waiters_: a sibling
    // pump completing during a yield could drain this stream's response without
    // waking it.
    const auto connection_unusable = [this]() noexcept {
        return !conn_ || !fd_ || state_ == ConnectionState::CLOSED || state_ == ConnectionState::CLOSING ||
               state_ == ConnectionState::FAILED;
    };
    if (connection_unusable()) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (!io_pump_active_) {
        struct PumpGuard {
            OpenSslQuicConnection& self;

            explicit PumpGuard(OpenSslQuicConnection& connection) noexcept : self(connection) {
                self.io_pump_active_ = true;
            }

            PumpGuard(const PumpGuard&) = delete;
            PumpGuard& operator=(const PumpGuard&) = delete;

            ~PumpGuard() noexcept {
                self.pump_scope_ = nullptr;
                self.io_pump_active_ = false;
                self.notify_all_waiters();
            }
        };

        const PumpGuard guard{*this};
        auto pumped = co_await pump_io();
        if (!pumped) {
            co_return std::unexpected(pumped.error());
        }
        if (connection_unusable()) {
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
        co_return {};
    }

    // Another stream is already driving poll() for this UDP socket; wait for it
    // to call SSL_handle_events() and wake all parked streams.
    coro::Notification note;
    io_waiters_.push_back(&note);
    try {
        co_await note.wait();
    } catch (const coro::Cancelled&) {
        std::erase(io_waiters_, &note);
        throw;
    }
    std::erase(io_waiters_, &note);
    if (connection_unusable()) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    co_return {};
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::handshake() {
    co_await coro::checkpoint();
    for (;;) {
        ERR_clear_error();
        const int result = SSL_connect(conn_.get());
        if (result == 1) {
            co_return {};
        }
        switch (classify_ssl_error(SSL_get_error(conn_.get(), result))) {
            case SslIoAction::WAIT_IO:
                if (auto waited = co_await wait_for_io(); !waited) {
                    co_return std::unexpected(waited.error());
                }
                break;
            case SslIoAction::ZERO_RETURN:
            case SslIoAction::FAILED:
                SPDLOG_ERROR(R"(QUIC handshake failed for "{}": {})", peer_label(), detail::ssl_errors());
                co_return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
        }
    }
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::ensure_connected() {
    co_await coro::checkpoint();
    auto guard = co_await connect_mutex_.lock();
    if (connected()) {
        co_return {};
    }
    if (active_streams_ > 0) {
        // Wait until exiting streams release the dead handle before reconnecting.
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    teardown_now();

    if (auto prepared = open_and_prepare(); !prepared) {
        teardown_now();
        co_return std::unexpected(prepared.error());
    }
    try {
        if (auto handshaken = co_await handshake(); !handshaken) {
            teardown_now();
            co_return std::unexpected(handshaken.error());
        }
    } catch (const coro::Cancelled&) {
        teardown_now();
        throw;
    }
    state_ = ConnectionState::ESTABLISHED;
    if (logging::level_enabled(spdlog::level::debug)) {
        SPDLOG_DEBUG(R"(QUIC session established with "{}" ({}))", peer_label(), SSL_get_version(conn_.get()));
    }
    co_return {};
}

QuicStreamError OpenSslQuicConnection::connection_failed_error() const noexcept {
    std::optional<std::uint64_t> conn_app_code;
    [[maybe_unused]] const bool closed = query_conn_closed(conn_.get(), conn_app_code);
    return QuicStreamError::connection_failed(conn_app_code);
}

std::expected<OpenSslQuicConnection::SslPtr, QuicStreamError> OpenSslQuicConnection::open_stream() {
    drive_events();
    ERR_clear_error();
    SslPtr stream{SSL_new_stream(conn_.get(), 0)};
    if (stream) {
        return stream;
    }

#ifdef SSL_R_STREAM_COUNT_LIMITED
    const unsigned long ssl_err = ERR_peek_last_error();
#endif
    std::optional<std::uint64_t> conn_app_code;
    const bool conn_closed = query_conn_closed(conn_.get(), conn_app_code);
    const bool stream_limited =
#ifdef SSL_R_STREAM_COUNT_LIMITED
        !conn_closed && ERR_GET_LIB(ssl_err) == ERR_LIB_SSL && ERR_GET_REASON(ssl_err) == SSL_R_STREAM_COUNT_LIMITED;
#else
        false;
#endif
    if (!stream_limited) {
        fail_connection();
    }
    if (logging::level_enabled(spdlog::level::debug)) {
        SPDLOG_DEBUG("QUIC SSL_new_stream failed: {}", detail::ssl_errors());
    } else {
        ERR_clear_error();
    }
    if (stream_limited) {
        return std::unexpected(QuicStreamError::stream_limit());
    }
    return std::unexpected(QuicStreamError::connection_failed(conn_app_code));
}

QuicStreamError OpenSslQuicConnection::handle_write_failure(SSL* stream) {
    const StreamFailureClassification classified = classify_stream_failure(conn_.get(), stream, StreamDirection::WRITE);
    const QuicStreamError err = classified.error;
    if (err.code() == QuicStreamErrorCode::CONNECTION_FAILED) {
        fail_connection();
    } else if (classified.send_side_open) {
        reset_stream_send_side(stream, app_errors_.stream_cancel);
    }
    if (logging::level_enabled(spdlog::level::debug)) {
        if (err.code() == QuicStreamErrorCode::STREAM_RESET && err.app_error_code()) {
            SPDLOG_DEBUG("QUIC stream write aborted by peer with error code 0x{:x}: {}", *err.app_error_code(),
                         detail::ssl_errors());
        } else {
            SPDLOG_DEBUG("QUIC stream write failed: {}", detail::ssl_errors());
        }
    } else {
        ERR_clear_error();
    }
    return err;
}

coro::Task<std::expected<void, QuicStreamError>> OpenSslQuicConnection::write_request(
    SSL* stream, const std::span<const std::uint8_t> request) {
#ifdef SSL_WRITE_FLAG_CONCLUDE
    // Some QUIC servers do not dispatch a request when its FIN arrives in a
    // separate empty STREAM frame. Write the payload and FIN together; if a
    // partial write occurs, OpenSSL leaves the stream open until the final
    // slice completes.
    auto remaining = request;
    for (;;) {
        if (!connected()) {
            co_return std::unexpected(connection_failed_error());
        }
        ERR_clear_error();
        std::size_t written = 0;
        const int ok = SSL_write_ex2(stream, remaining.data(), remaining.size(), SSL_WRITE_FLAG_CONCLUDE, &written);
        if (ok == 1) {
            if (written == remaining.size()) {
                co_return {};
            }
            if (written > 0) {
                remaining = remaining.subspan(written);
                continue;
            }
            SPDLOG_DEBUG("QUIC stream write made no progress with {} bytes remaining", remaining.size());
            reset_stream_send_side(stream, app_errors_.stream_cancel);
            co_return std::unexpected(QuicStreamError::stream_reset());
        }
        switch (classify_ssl_error(SSL_get_error(stream, ok))) {
            case SslIoAction::WAIT_IO:
                if (auto waited = co_await wait_for_io(); !waited) {
                    const QuicStreamError err = connection_failed_error();
                    fail_connection();
                    co_return std::unexpected(err);
                }
                break;
            case SslIoAction::ZERO_RETURN:
            case SslIoAction::FAILED:
                co_return std::unexpected(handle_write_failure(stream));
        }
    }
#else
    // OpenSSL < 3.3 has no single-call payload-and-FIN write operation.
    auto remaining = request;
    while (!remaining.empty()) {
        if (!connected()) {
            co_return std::unexpected(connection_failed_error());
        }
        ERR_clear_error();
        std::size_t written = 0;
        const int ok = SSL_write_ex(stream, remaining.data(), remaining.size(), &written);
        if (ok == 1 && written > 0) {
            remaining = remaining.subspan(written);
            continue;
        }
        switch (classify_ssl_error(SSL_get_error(stream, ok))) {
            case SslIoAction::WAIT_IO:
                if (auto waited = co_await wait_for_io(); !waited) {
                    const QuicStreamError err = connection_failed_error();
                    fail_connection();
                    co_return std::unexpected(err);
                }
                break;
            case SslIoAction::ZERO_RETURN:
            case SslIoAction::FAILED:
                co_return std::unexpected(handle_write_failure(stream));
        }
    }

    // Conclude the send side (FIN).
    ERR_clear_error();
    if (SSL_stream_conclude(stream, 0) != 1) {
        co_return std::unexpected(handle_write_failure(stream));
    }
    co_return {};
#endif
}

coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> OpenSslQuicConnection::read_response(
    SSL* stream, const std::size_t max_response_bytes) {
    std::vector<std::uint8_t> response;
    std::array<std::uint8_t, 4096> chunk{};
    for (;;) {
        if (!connected()) {
            co_return std::unexpected(connection_failed_error());
        }
        ERR_clear_error();
        std::size_t read_bytes = 0;
        const int ok = SSL_read_ex(stream, chunk.data(), chunk.size(), &read_bytes);
        if (ok == 1 && read_bytes > 0) {
            assert(response.size() <= max_response_bytes);
            if (read_bytes > max_response_bytes - response.size()) {
                if (logging::level_enabled(spdlog::level::debug)) {
                    SPDLOG_DEBUG("QUIC stream response exceeded {} byte limit", max_response_bytes);
                }
                co_return std::unexpected(QuicStreamError::response_too_large());
            }
            response.insert(response.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(read_bytes));
            continue;
        }
        switch (classify_ssl_error(SSL_get_error(stream, ok))) {
            case SslIoAction::ZERO_RETURN:
                co_return response;
            case SslIoAction::WAIT_IO:
                if (auto waited = co_await wait_for_io(); !waited) {
                    const QuicStreamError err = connection_failed_error();
                    fail_connection();
                    co_return std::unexpected(err);
                }
                break;
            case SslIoAction::FAILED: {
                const QuicStreamError err = classify_stream_failure(conn_.get(), stream, StreamDirection::READ).error;
                if (err.code() == QuicStreamErrorCode::CONNECTION_FAILED) {
                    fail_connection();
                }
                if (logging::level_enabled(spdlog::level::debug)) {
                    if (err.code() == QuicStreamErrorCode::STREAM_RESET && err.app_error_code()) {
                        SPDLOG_DEBUG("QUIC stream reset by peer with error code 0x{:x}: {}", *err.app_error_code(),
                                     detail::ssl_errors());
                    } else {
                        SPDLOG_DEBUG("QUIC stream read failed: {}", detail::ssl_errors());
                    }
                } else {
                    ERR_clear_error();
                }
                co_return std::unexpected(err);
            }
        }
    }
}

coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> OpenSslQuicConnection::exchange_stream(
    const std::span<const std::uint8_t> request, const std::size_t max_response_bytes) {
    co_await coro::checkpoint();
    if (!connected()) {
        co_return std::unexpected(connection_failed_error());
    }

    struct ActiveStreamGuard {
        OpenSslQuicConnection& self;

        explicit ActiveStreamGuard(OpenSslQuicConnection& connection) noexcept : self(connection) {
            ++self.active_streams_;
        }

        ActiveStreamGuard(const ActiveStreamGuard&) = delete;
        ActiveStreamGuard& operator=(const ActiveStreamGuard&) = delete;

        ~ActiveStreamGuard() noexcept { self.finish_stream(); }
    };

    // Declaration order guarantees `stream` is destroyed before `active_guard`
    // calls `finish_stream()`, which may tear down `conn_`.
    const ActiveStreamGuard active_guard{*this};
    SslPtr stream;
    bool send_concluded = false;
    try {
        auto opened = open_stream();
        if (!opened) {
            co_return std::unexpected(opened.error());
        }
        stream = std::move(*opened);

        if (auto written = co_await write_request(stream.get(), request); !written) {
            stream.reset();
            if (written.error().code() != QuicStreamErrorCode::CONNECTION_FAILED) {
                drive_events();
            }
            co_return std::unexpected(written.error());
        }
        send_concluded = true;
        drive_events();

        auto response = co_await read_response(stream.get(), max_response_bytes);
        if (!response) {
            // Freeing the stream after send-side FIN transmits STOP_SENDING on the
            // receive half so only the failing stream is aborted.
            stream.reset();
            if (response.error().code() != QuicStreamErrorCode::CONNECTION_FAILED) {
                drive_events();
            }
            co_return std::unexpected(response.error());
        }
        stream.reset();
        co_return std::move(*response);
    } catch (const coro::Cancelled&) {
        if (stream && connected()) {
            // Cancel only this stream so concurrent queries keep running.
            // SSL_stream_reset() only resets the send half (RESET_STREAM); after
            // send-side FIN it fails without affecting the receive half, and
            // OpenSSL 3.2–3.5 has no public API to set a custom STOP_SENDING
            // error code, so freeing `stream` emits STOP_SENDING(0).
            if (!send_concluded) {
                reset_stream_send_side(stream.get(), app_errors_.stream_cancel);
            }
            stream.reset();
            drive_events();
        } else {
            stream.reset();
        }
        throw;
    } catch (...) {
        ERR_clear_error();
        throw;
    }
}

void OpenSslQuicConnection::close() noexcept {
    if (active_streams_ > 0) {
        if (state_ == ConnectionState::ESTABLISHED) {
            state_ = ConnectionState::CLOSING;
        }
        wake_all_io();
        return;
    }
    teardown_now();
}

bool OpenSslQuicConnection::connected() const noexcept {
    assert(state_ != ConnectionState::ESTABLISHED || (conn_ != nullptr && fd_));
    return state_ == ConnectionState::ESTABLISHED;
}

}  // namespace net
