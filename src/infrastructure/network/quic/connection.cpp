//
// net — OpenSslQuicConnection implementation (OpenSSL >= 3.2 QUIC client).
//

#include "connection.h"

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

coro::Task<std::expected<void, IoError>> OpenSslQuicConnection::wait_for_io() {
    co_await coro::checkpoint();
    if (!conn_ || !fd_) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }

    SSL_handle_events(conn_.get());

    const bool want_write = SSL_net_write_desired(conn_.get()) != 0;
    const bool want_read = SSL_net_read_desired(conn_.get()) != 0;
    timeval tv{};
    int is_infinite = 0;
    if (SSL_get_event_timeout(conn_.get(), &tv, &is_infinite) != 1) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }

    if (is_infinite == 0) {
        const auto timeout = std::chrono::seconds{tv.tv_sec} + std::chrono::microseconds{tv.tv_usec};
        if (timeout <= std::chrono::microseconds::zero()) {
            // Timer already due: process QUIC events and yield to the loop so
            // sibling coroutines cannot be starved if the timer stays zero.
            SSL_handle_events(conn_.get());
            co_await coro::sleep_for(coro::Duration::zero());
            co_return {};
        }
        if (want_write || want_read) {
            const auto outcome = co_await coro::with_timeout(
                timeout, [fd = fd_.get(), want_write]() { return wait_fd_direction(fd, want_write); });
            if (!outcome.timed_out && *outcome) {
                SPDLOG_DEBUG("QUIC fd wait failed: {}", outcome->message());
                co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
            SSL_handle_events(conn_.get());
            co_return {};
        }
        co_await coro::sleep_for(timeout);
        SSL_handle_events(conn_.get());
        co_return {};
    }

    if (want_write || want_read) {
        if (const std::error_code wait = co_await wait_fd_direction(fd_.get(), want_write)) {
            SPDLOG_DEBUG("QUIC fd wait failed: {}", wait.message());
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
        SSL_handle_events(conn_.get());
        co_return {};
    }

    co_return std::unexpected(IoError::CONNECTION_FAILED);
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
    if (connected()) {
        co_return {};
    }
    close();

    if (auto prepared = open_and_prepare(); !prepared) {
        close();
        co_return std::unexpected(prepared.error());
    }
    try {
        if (auto handshaken = co_await handshake(); !handshaken) {
            close();
            co_return std::unexpected(handshaken.error());
        }
    } catch (const coro::Cancelled&) {
        close();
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

    try {
        SSL_handle_events(conn_.get());
        SslPtr stream{SSL_new_stream(conn_.get(), 0)};
        if (!stream) {
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG("QUIC SSL_new_stream failed: {}", detail::ssl_errors());
            }
            state_ = ConnectionState::FAILED;
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }

        // Write the full request payload onto the new bidirectional stream.
        auto remaining = request;
        while (!remaining.empty()) {
            std::size_t written = 0;
            const int ok = SSL_write_ex(stream.get(), remaining.data(), remaining.size(), &written);
            if (ok == 1 && written > 0) {
                remaining = remaining.subspan(written);
                continue;
            }
            switch (classify_ssl_error(SSL_get_error(stream.get(), ok))) {
                case SslIoAction::WAIT_IO:
                    if (auto waited = co_await wait_for_io(); !waited) {
                        state_ = ConnectionState::FAILED;
                        co_return std::unexpected(waited.error());
                    }
                    break;
                case SslIoAction::ZERO_RETURN:
                case SslIoAction::FAILED:
                    if (logging::level_enabled(spdlog::level::debug)) {
                        SPDLOG_DEBUG("QUIC stream write failed: {}", detail::ssl_errors());
                    }
                    state_ = ConnectionState::FAILED;
                    co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
        }

        // Conclude the send side (FIN) as required by RFC 9250 §4.2.
        if (SSL_stream_conclude(stream.get(), 0) != 1) {
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG("QUIC SSL_stream_conclude failed: {}", detail::ssl_errors());
            }
            state_ = ConnectionState::FAILED;
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
        SSL_handle_events(conn_.get());

        // Read the complete response stream until the peer sends FIN.
        std::vector<std::uint8_t> response;
        std::array<std::uint8_t, 4096> chunk{};
        for (;;) {
            std::size_t read_bytes = 0;
            const int ok = SSL_read_ex(stream.get(), chunk.data(), chunk.size(), &read_bytes);
            if (ok == 1 && read_bytes > 0) {
                if (response.size() + read_bytes > max_response_bytes) {
                    if (logging::level_enabled(spdlog::level::debug)) {
                        SPDLOG_DEBUG("QUIC stream response exceeded {} byte limit", max_response_bytes);
                    }
                    state_ = ConnectionState::FAILED;
                    co_return std::unexpected(IoError::RESPONSE_TOO_LARGE);
                }
                response.insert(response.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(read_bytes));
                continue;
            }
            switch (classify_ssl_error(SSL_get_error(stream.get(), ok))) {
                case SslIoAction::ZERO_RETURN:
                    co_return response;
                case SslIoAction::WAIT_IO:
                    if (auto waited = co_await wait_for_io(); !waited) {
                        state_ = ConnectionState::FAILED;
                        co_return std::unexpected(waited.error());
                    }
                    break;
                case SslIoAction::FAILED:
                    if (logging::level_enabled(spdlog::level::debug)) {
                        SPDLOG_DEBUG("QUIC stream read failed: {}", detail::ssl_errors());
                    }
                    state_ = ConnectionState::FAILED;
                    co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
        }
    } catch (const coro::Cancelled&) {
        close();
        throw;
    }
}

void OpenSslQuicConnection::close() noexcept {
    state_ = ConnectionState::CLOSED;
    // Free SSL before closing the UDP socket it borrows via BIO_NOCLOSE.
    conn_.reset();
    fd_.reset();
}

bool OpenSslQuicConnection::connected() const noexcept {
    assert(state_ != ConnectionState::ESTABLISHED || (conn_ != nullptr && fd_));
    return state_ == ConnectionState::ESTABLISHED;
}

}  // namespace net
