//
// net — OpenSslQuicConnection implementation (OpenSSL >= 3.2 QUIC client).
//

#include "connection.h"

#include <array>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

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
#include "infrastructure/network/tls/detail/ssl_util.h"
#include "infrastructure/network/tls/openssl_error.hpp"
#include "infrastructure/network/tls/session_config.h"
#include "infrastructure/network/transport/socket_ops.h"

namespace net {
namespace {

struct BioAddrDeleter {
    void operator()(BIO_ADDR* addr) const noexcept { BIO_ADDR_free(addr); }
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

/// Write a slice of a QUIC request stream (with combined FIN on OpenSSL >= 3.3).
[[nodiscard]] int write_stream_slice(SSL* stream, std::span<const std::uint8_t> remaining,
                                     std::size_t& written) noexcept {
#ifdef SSL_WRITE_FLAG_CONCLUDE
    return SSL_write_ex2(stream, remaining.data(), remaining.size(), SSL_WRITE_FLAG_CONCLUDE, &written);
#else
    return SSL_write_ex(stream, remaining.data(), remaining.size(), &written);
#endif
}

}  // namespace

OpenSslQuicConnection::OpenSslQuicConnection(domain::InetAddress address, const std::uint16_t port,
                                             std::shared_ptr<const QuicContext> context, ConnectOptions options,
                                             TlsOptions tls_options, const QuicAppErrorCodes app_errors)
    : address_(address), port_(port), connect_options_(std::move(options)), tls_options_(std::move(tls_options)),
      app_errors_(app_errors), context_(std::move(context)) {}

OpenSslQuicConnection::~OpenSslQuicConnection() noexcept {
    close();
}

std::string OpenSslQuicConnection::peer_label() const {
    return detail::format_peer_label(tls_options_, address_, port_);
}

bool OpenSslQuicConnection::is_connection_usable(const void* context) noexcept {
    const auto* self = static_cast<const OpenSslQuicConnection*>(context);
    return self->conn_ && self->fd_ && self->state_ != ConnectionState::CLOSED &&
           self->state_ != ConnectionState::CLOSING && self->state_ != ConnectionState::FAILED;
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

    detail::SslPtr ssl{detail::QuicOpenSslAccess::create_ssl(*context_)};
    if (!ssl) {
        SPDLOG_ERROR("QUIC SSL_new failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }

    BIO* bio = BIO_new_dgram(fd_.get(), BIO_NOCLOSE);
    if (bio == nullptr) {
        SPDLOG_ERROR("QUIC BIO_new_dgram failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    SSL_set_bio(ssl.get(), bio, bio);

    if (SSL_set1_initial_peer_addr(ssl.get(), peer_bio_addr.get()) != 1) {
        SPDLOG_ERROR("SSL_set1_initial_peer_addr failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (SSL_set_blocking_mode(ssl.get(), 0) != 1) {
        SPDLOG_ERROR("SSL_set_blocking_mode failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (SSL_set_default_stream_mode(ssl.get(), SSL_DEFAULT_STREAM_MODE_NONE) != 1) {
        SPDLOG_ERROR("SSL_set_default_stream_mode failed: {}", detail::ssl_errors());
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (auto identified = detail::apply_verification_identity(ssl.get(), SSL_get0_param(ssl.get()),
                                                              detail::verification_identity(tls_options_, address_));
        !identified) {
        return identified;
    }
    if (auto offered = detail::apply_alpn(ssl.get(), tls_options_.alpn_proto); !offered) {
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
    io_pump_.wake_all();
}

void OpenSslQuicConnection::finish_operation() noexcept {
    assert(active_ops_ > 0);
    --active_ops_;
    if (active_ops_ == 0 && (state_ == ConnectionState::CLOSING || state_ == ConnectionState::FAILED)) {
        teardown_now();
    }
}

void OpenSslQuicConnection::fail_connection() noexcept {
    // CLOSING is monotonic: an intentional close must never be overwritten by
    // FAILED, otherwise the last exiting operation skips SSL_shutdown_ex().
    if (state_ == ConnectionState::ESTABLISHED) {
        state_ = ConnectionState::FAILED;
    }
    io_pump_.wake_all();
}

void OpenSslQuicConnection::teardown_now() noexcept {
    // Cancel active poll/waiters before freeing SSL and closing the UDP socket.
    io_pump_.reset();
    if (conn_ && (state_ == ConnectionState::ESTABLISHED || state_ == ConnectionState::CLOSING)) {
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
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::wait_for_io() {
    co_return co_await io_pump_.wait(conn_.get(), fd_.get(), &OpenSslQuicConnection::is_connection_usable, this);
}

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::handshake() {
    co_await coro::checkpoint();
    for (;;) {
        ERR_clear_error();
        const int result = SSL_connect(conn_.get());
        if (result == 1) {
            co_return {};
        }
        switch (detail::classify_ssl_error(SSL_get_error(conn_.get(), result))) {
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                if (auto waited = co_await wait_for_io(); !waited) {
                    co_return std::unexpected(waited.error());
                }
                break;
            case detail::SslWaitAction::END_OF_STREAM:
            case detail::SslWaitAction::FAILED:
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
    if (active_ops_ > 0) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    teardown_now();

    if (auto prepared = open_and_prepare(); !prepared) {
        teardown_now();
        co_return std::unexpected(prepared.error());
    }

    struct HandshakeOpGuard {
        OpenSslQuicConnection& self;

        explicit HandshakeOpGuard(OpenSslQuicConnection& connection) noexcept : self(connection) { ++self.active_ops_; }

        HandshakeOpGuard(const HandshakeOpGuard&) = delete;
        HandshakeOpGuard& operator=(const HandshakeOpGuard&) = delete;

        ~HandshakeOpGuard() noexcept { self.finish_operation(); }
    };

    {
        const HandshakeOpGuard handshake_guard{*this};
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
        if (state_ == ConnectionState::CLOSING) {
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
        state_ = ConnectionState::ESTABLISHED;
    }
    if (logging::level_enabled(spdlog::level::debug)) {
        SPDLOG_DEBUG(R"(QUIC session established with "{}" ({}))", peer_label(), SSL_get_version(conn_.get()));
    }
    co_return {};
}

QuicStreamError OpenSslQuicConnection::connection_failed_error() const noexcept {
    std::optional<std::uint64_t> conn_app_code;
    [[maybe_unused]] const bool closed = quic::query_conn_closed(conn_.get(), conn_app_code);
    return QuicStreamError::connection_failed(conn_app_code);
}

std::expected<detail::SslPtr, QuicStreamError> OpenSslQuicConnection::open_stream() {
    drive_events();
    ERR_clear_error();
    detail::SslPtr stream{SSL_new_stream(conn_.get(), 0)};
    if (stream) {
        return stream;
    }

    const unsigned long ssl_err = ERR_peek_last_error();
    std::optional<std::uint64_t> conn_app_code;
    const bool conn_closed = quic::query_conn_closed(conn_.get(), conn_app_code);
    const bool stream_limited = quic::is_stream_count_limited(conn_closed, ssl_err);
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

QuicStreamError OpenSslQuicConnection::handle_write_failure(ssl_st* stream) {
    const auto classified = quic::classify_stream_failure(conn_.get(), stream, quic::StreamDirection::WRITE);
    const QuicStreamError err = classified.error;
    if (err.code() == QuicStreamErrorCode::CONNECTION_FAILED) {
        fail_connection();
    } else if (classified.send_side_open) {
        quic::reset_stream_send_side(stream, app_errors_.stream_cancel);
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
    ssl_st* stream, const std::span<const std::uint8_t> request) {
    auto remaining = request;
    for (;;) {
        if (!connected()) {
            co_return std::unexpected(connection_failed_error());
        }
#ifndef SSL_WRITE_FLAG_CONCLUDE
        if (remaining.empty()) {
            break;
        }
#endif
        ERR_clear_error();
        std::size_t written = 0;
        const int ok = write_stream_slice(stream, remaining, written);
        if (ok == 1) {
            if (written == remaining.size()) {
#ifdef SSL_WRITE_FLAG_CONCLUDE
                co_return {};
#else
                break;
#endif
            }
            if (written > 0) {
                remaining = remaining.subspan(written);
                continue;
            }
            SPDLOG_DEBUG("QUIC stream write made no progress with {} bytes remaining", remaining.size());
            quic::reset_stream_send_side(stream, app_errors_.stream_cancel);
            co_return std::unexpected(QuicStreamError::stream_reset());
        }
        switch (detail::classify_ssl_error(SSL_get_error(stream, ok))) {
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                if (auto waited = co_await wait_for_io(); !waited) {
                    const QuicStreamError err = connection_failed_error();
                    fail_connection();
                    co_return std::unexpected(err);
                }
                break;
            case detail::SslWaitAction::END_OF_STREAM:
            case detail::SslWaitAction::FAILED:
                co_return std::unexpected(handle_write_failure(stream));
        }
    }

#ifndef SSL_WRITE_FLAG_CONCLUDE
    ERR_clear_error();
    if (SSL_stream_conclude(stream, 0) != 1) {
        co_return std::unexpected(handle_write_failure(stream));
    }
#endif
    co_return {};
}

coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> OpenSslQuicConnection::read_response(
    ssl_st* stream, const std::size_t max_response_bytes) {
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
        switch (detail::classify_ssl_error(SSL_get_error(stream, ok))) {
            case detail::SslWaitAction::END_OF_STREAM:
                co_return response;
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                if (auto waited = co_await wait_for_io(); !waited) {
                    const QuicStreamError err = connection_failed_error();
                    fail_connection();
                    co_return std::unexpected(err);
                }
                break;
            case detail::SslWaitAction::FAILED: {
                const QuicStreamError err =
                    quic::classify_stream_failure(conn_.get(), stream, quic::StreamDirection::READ).error;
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
            ++self.active_ops_;
        }

        ActiveStreamGuard(const ActiveStreamGuard&) = delete;
        ActiveStreamGuard& operator=(const ActiveStreamGuard&) = delete;

        ~ActiveStreamGuard() noexcept { self.finish_operation(); }
    };

    const ActiveStreamGuard active_guard{*this};
    detail::SslPtr stream;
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
            if (!send_concluded) {
                quic::reset_stream_send_side(stream.get(), app_errors_.stream_cancel);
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
    if (active_ops_ > 0) {
        if (state_ == ConnectionState::ESTABLISHED || state_ == ConnectionState::HANDSHAKING) {
            state_ = ConnectionState::CLOSING;
        }
        io_pump_.wake_all();
        return;
    }
    teardown_now();
}

bool OpenSslQuicConnection::connected() const noexcept {
    assert(state_ != ConnectionState::ESTABLISHED || (conn_ != nullptr && fd_));
    return state_ == ConnectionState::ESTABLISHED;
}

}  // namespace net
