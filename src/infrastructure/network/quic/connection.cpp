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
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/ssl.h>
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

constexpr std::uint64_t DOQ_NO_ERROR = 0x00;           // RFC 9250 §4.3
constexpr std::uint64_t DOQ_REQUEST_CANCELLED = 0x03;  // RFC 9250 §4.3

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

}  // namespace

void OpenSslQuicConnection::SslDeleter::operator()(SSL* ssl) const noexcept {
    SSL_free(ssl);
}

OpenSslQuicConnection::OpenSslQuicConnection(domain::InetAddress address, const std::uint16_t port,
                                             std::shared_ptr<const QuicContext> context, ConnectOptions options,
                                             TlsOptions tls_options)
    : address_(address), port_(port), connect_options_(std::move(options)), tls_options_(std::move(tls_options)),
      alpn_proto_(tls_options_.alpn_proto.begin(), tls_options_.alpn_proto.end()), context_(std::move(context)) {}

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
    if (active_streams_ == 0 && close_requested_) {
        teardown_now();
    }
}

void OpenSslQuicConnection::fail_connection() noexcept {
    if (state_ == ConnectionState::ESTABLISHED) {
        state_ = ConnectionState::FAILED;
    }
    notify_all_waiters();
}

void OpenSslQuicConnection::teardown_now() noexcept {
    close_requested_ = false;
    io_pump_active_ = false;
    if (conn_ && state_ == ConnectionState::ESTABLISHED) {
        // RFC 9250 §4.3: close gracefully with DOQ_NO_ERROR without blocking the loop.
        const SSL_SHUTDOWN_EX_ARGS shutdown_args{.quic_error_code = DOQ_NO_ERROR, .quic_reason = nullptr};
        [[maybe_unused]] const int shutdown_ok = SSL_shutdown_ex(
            conn_.get(), SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_BLOCK, &shutdown_args, sizeof(shutdown_args));
        SSL_handle_events(conn_.get());
    }
    state_ = ConnectionState::CLOSED;
    // Free SSL before closing the UDP socket it borrows via BIO_NOCLOSE.
    conn_.reset();
    fd_.reset();
    notify_all_waiters();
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
    if (!conn_ || !fd_ || close_requested_) {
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
        co_return co_await pump_io();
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
    if (!conn_ || !fd_ || state_ == ConnectionState::CLOSED || state_ == ConnectionState::FAILED || close_requested_) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    co_return {};
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::handshake() {
    co_await coro::checkpoint();
    for (;;) {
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

coro::Task<std::expected<std::vector<std::uint8_t>, IoError>> OpenSslQuicConnection::exchange_stream(
    const std::span<const std::uint8_t> request, const std::size_t max_response_bytes) {
    co_await coro::checkpoint();
    if (!connected()) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }

    ++active_streams_;
    SslPtr stream;
    try {
        drive_events();
        stream.reset(SSL_new_stream(conn_.get(), 0));
        if (!stream) {
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG("QUIC SSL_new_stream failed: {}", detail::ssl_errors());
            }
            fail_connection();
            finish_stream();
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }

#ifdef SSL_WRITE_FLAG_CONCLUDE
        // Some QUIC servers do not dispatch a request when its FIN arrives in a
        // separate empty STREAM frame. Write the payload and FIN together.
        for (;;) {
            if (!connected()) {
                stream.reset();
                finish_stream();
                co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
            std::size_t written = 0;
            const int ok =
                SSL_write_ex2(stream.get(), request.data(), request.size(), SSL_WRITE_FLAG_CONCLUDE, &written);
            if (ok == 1) {
                if (written == request.size()) {
                    break;
                }
                if (logging::level_enabled(spdlog::level::debug)) {
                    SPDLOG_DEBUG("QUIC stream write cannot conclude after a short write: {} of {} bytes", written,
                                 request.size());
                }
                fail_connection();
                stream.reset();
                finish_stream();
                co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
            switch (classify_ssl_error(SSL_get_error(stream.get(), ok))) {
                case SslIoAction::WAIT_IO:
                    if (auto waited = co_await wait_for_io(); !waited) {
                        fail_connection();
                        stream.reset();
                        finish_stream();
                        co_return std::unexpected(waited.error());
                    }
                    break;
                case SslIoAction::ZERO_RETURN:
                case SslIoAction::FAILED:
                    if (logging::level_enabled(spdlog::level::debug)) {
                        SPDLOG_DEBUG("QUIC stream write failed: {}", detail::ssl_errors());
                    }
                    fail_connection();
                    stream.reset();
                    finish_stream();
                    co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
        }
#else
        // OpenSSL < 3.3 has no single-call payload-and-FIN write operation.
        auto remaining = request;
        while (!remaining.empty()) {
            if (!connected()) {
                stream.reset();
                finish_stream();
                co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
            std::size_t written = 0;
            const int ok = SSL_write_ex(stream.get(), remaining.data(), remaining.size(), &written);
            if (ok == 1 && written > 0) {
                remaining = remaining.subspan(written);
                continue;
            }
            switch (classify_ssl_error(SSL_get_error(stream.get(), ok))) {
                case SslIoAction::WAIT_IO:
                    if (auto waited = co_await wait_for_io(); !waited) {
                        fail_connection();
                        stream.reset();
                        finish_stream();
                        co_return std::unexpected(waited.error());
                    }
                    break;
                case SslIoAction::ZERO_RETURN:
                case SslIoAction::FAILED:
                    if (logging::level_enabled(spdlog::level::debug)) {
                        SPDLOG_DEBUG("QUIC stream write failed: {}", detail::ssl_errors());
                    }
                    fail_connection();
                    stream.reset();
                    finish_stream();
                    co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
        }

        // Conclude the send side (FIN) as required by RFC 9250 §4.2.
        if (SSL_stream_conclude(stream.get(), 0) != 1) {
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG("QUIC SSL_stream_conclude failed: {}", detail::ssl_errors());
            }
            fail_connection();
            stream.reset();
            finish_stream();
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
#endif
        drive_events();

        // Read the complete response stream until the peer sends FIN.
        std::vector<std::uint8_t> response;
        std::array<std::uint8_t, 4096> chunk{};
        for (;;) {
            if (!connected()) {
                stream.reset();
                finish_stream();
                co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
            std::size_t read_bytes = 0;
            const int ok = SSL_read_ex(stream.get(), chunk.data(), chunk.size(), &read_bytes);
            if (ok == 1 && read_bytes > 0) {
                if (response.size() + read_bytes > max_response_bytes) {
                    if (logging::level_enabled(spdlog::level::debug)) {
                        SPDLOG_DEBUG("QUIC stream response exceeded {} byte limit", max_response_bytes);
                    }
                    // Reset only this oversized stream so sibling streams stay alive.
                    const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = DOQ_REQUEST_CANCELLED};
                    [[maybe_unused]] const int reset_ok =
                        SSL_stream_reset(stream.get(), &reset_args, sizeof(reset_args));
                    drive_events();
                    stream.reset();
                    finish_stream();
                    co_return std::unexpected(IoError::RESPONSE_TOO_LARGE);
                }
                response.insert(response.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(read_bytes));
                continue;
            }
            switch (classify_ssl_error(SSL_get_error(stream.get(), ok))) {
                case SslIoAction::ZERO_RETURN:
                    stream.reset();
                    finish_stream();
                    co_return response;
                case SslIoAction::WAIT_IO:
                    if (auto waited = co_await wait_for_io(); !waited) {
                        fail_connection();
                        stream.reset();
                        finish_stream();
                        co_return std::unexpected(waited.error());
                    }
                    break;
                case SslIoAction::FAILED:
                    if (logging::level_enabled(spdlog::level::debug)) {
                        SPDLOG_DEBUG("QUIC stream read failed: {}", detail::ssl_errors());
                    }
                    fail_connection();
                    stream.reset();
                    finish_stream();
                    co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
        }
    } catch (const coro::Cancelled&) {
        if (stream && conn_) {
            // RFC 9250 §4.3.1: cancel only this stream so concurrent queries keep running.
            const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = DOQ_REQUEST_CANCELLED};
            [[maybe_unused]] const int reset_ok = SSL_stream_reset(stream.get(), &reset_args, sizeof(reset_args));
            drive_events();
        }
        stream.reset();
        finish_stream();
        throw;
    } catch (...) {
        stream.reset();
        finish_stream();
        throw;
    }
}

void OpenSslQuicConnection::close() noexcept {
    if (active_streams_ > 0) {
        close_requested_ = true;
        if (state_ == ConnectionState::ESTABLISHED) {
            state_ = ConnectionState::CLOSED;
        }
        notify_all_waiters();
        return;
    }
    teardown_now();
}

bool OpenSslQuicConnection::connected() const noexcept {
    assert(state_ != ConnectionState::ESTABLISHED || (conn_ != nullptr && fd_));
    return state_ == ConnectionState::ESTABLISHED;
}

}  // namespace net
