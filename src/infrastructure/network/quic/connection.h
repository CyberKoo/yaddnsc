//
// net — OpenSslQuicConnection: OpenSSL >= 3.2 QUIC client implementation.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONNECTION_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONNECTION_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <openssl/types.h>

#include "coro/async_mutex.hpp"
#include "coro/notification.hpp"
#include "coro/task.hpp"
#include "domain/network/inet_address.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "support/platform/fd.hpp"

#include "config_cmake.h"

namespace coro {
class CancelScope;
}  // namespace coro

namespace net {

class QuicContext;

#if YADDNSC_HAS_DOQ

/// Non-blocking OpenSSL QUIC client connection backed by a UDP socket.
///
/// Ownership: owns its UDP socket and OpenSSL QUIC handle; `close()` releases
/// both in safe order (SSL before fd), deferring actual teardown while streams
/// are still active.
/// Thread safety: loop thread only; supports multiple concurrent bidirectional
/// streams on one connection.
class OpenSslQuicConnection final : public QuicConnection {
public:
    /// @param address       Resolved peer IP address.
    /// @param port          Peer UDP port.
    /// @param context       Pre-built QUIC trust context; null fails closed.
    /// @param options       Outbound interface binding.
    /// @param tls_options   SNI / ALPN policy (ALPN is required by QUIC).
    /// @param app_errors    Outbound QUIC application error codes for graceful close and stream cancel.
    OpenSslQuicConnection(domain::InetAddress address, std::uint16_t port, std::shared_ptr<const QuicContext> context,
                          ConnectOptions options = {}, TlsOptions tls_options = {}, QuicAppErrorCodes app_errors = {});

    ~OpenSslQuicConnection() noexcept override;

    OpenSslQuicConnection(const OpenSslQuicConnection&) = delete;
    OpenSslQuicConnection& operator=(const OpenSslQuicConnection&) = delete;
    OpenSslQuicConnection(OpenSslQuicConnection&&) = delete;
    OpenSslQuicConnection& operator=(OpenSslQuicConnection&&) = delete;

    [[nodiscard]] coro::Task<std::expected<void, IoError>> ensure_connected() override;

    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> exchange_stream(
        std::span<const std::uint8_t> request, std::size_t max_response_bytes) override;

    void close() noexcept override;

    [[nodiscard]] bool connected() const noexcept override;

private:
    enum class ConnectionState { CLOSED, HANDSHAKING, ESTABLISHED, CLOSING, FAILED };

    struct SslDeleter {
        void operator()(SSL* ssl) const noexcept;
    };

    using SslPtr = std::unique_ptr<SSL, SslDeleter>;

    [[nodiscard]] std::expected<void, IoError> open_and_prepare();
    [[nodiscard]] coro::Task<std::expected<void, IoError>> handshake();
    [[nodiscard]] coro::Task<std::expected<void, IoError>> wait_for_io();
    [[nodiscard]] coro::Task<std::expected<void, IoError>> pump_io();
    [[nodiscard]] std::expected<SslPtr, QuicStreamError> open_stream();
    [[nodiscard]] coro::Task<std::expected<void, QuicStreamError>> write_request(SSL* stream,
                                                                                 std::span<const std::uint8_t> request);
    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> read_response(
        SSL* stream, std::size_t max_response_bytes);
    [[nodiscard]] QuicStreamError handle_write_failure(SSL* stream);
    [[nodiscard]] QuicStreamError connection_failed_error() const noexcept;
    void drive_events() noexcept;
    void wake_all_io() noexcept;
    void notify_all_waiters() noexcept;
    void finish_stream() noexcept;
    void teardown_now() noexcept;
    void fail_connection() noexcept;
    [[nodiscard]] std::string peer_label() const;

    domain::InetAddress address_;
    std::uint16_t port_{0};
    ConnectOptions connect_options_;
    TlsOptions tls_options_;
    QuicAppErrorCodes app_errors_;
    std::vector<unsigned char> alpn_proto_;
    std::shared_ptr<const QuicContext> context_;
    // Declaration order matters: conn_ borrows fd_, so conn_ must be destroyed first.
    Utils::UniqueFd fd_;
    SslPtr conn_;
    ConnectionState state_{ConnectionState::CLOSED};
    coro::AsyncMutex connect_mutex_;
    std::size_t active_streams_{0};
    bool io_pump_active_{false};
    coro::CancelScope* pump_scope_{nullptr};
    std::vector<coro::Notification*> io_waiters_;
};

#endif  // YADDNSC_HAS_DOQ

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONNECTION_H
