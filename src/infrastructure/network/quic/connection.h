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

#include "coro/async_mutex.hpp"
#include "coro/task.hpp"
#include "domain/network/inet_address.h"
#include "infrastructure/network/quic/io_pump.h"
#include "infrastructure/network/tls/ssl_handle.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "support/platform/fd.hpp"

#include "config_cmake.h"

namespace net {

class QuicContext;

#if YADDNSC_HAS_QUIC

/// Non-blocking OpenSSL QUIC client connection backed by a UDP socket.
///
/// Ownership: owns its UDP socket and OpenSSL QUIC handle; `close()` releases
/// both in safe order (SSL before fd), deferring actual teardown while streams
/// are still active.
/// Thread safety: loop thread only; supports multiple concurrent bidirectional
/// streams on one connection.
class OpenSslQuicConnection final : public QuicConnection {
public:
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

    /// Tracks an active handshake or stream operation so `close()` defers
    /// teardown until every in-flight operation unwinds.
    class ActiveOpGuard {
    public:
        explicit ActiveOpGuard(OpenSslQuicConnection& connection) noexcept : self_(connection) { ++self_.active_ops_; }

        ~ActiveOpGuard() noexcept { self_.finish_operation(); }

        ActiveOpGuard(const ActiveOpGuard&) = delete;
        ActiveOpGuard& operator=(const ActiveOpGuard&) = delete;
        ActiveOpGuard(ActiveOpGuard&&) = delete;
        ActiveOpGuard& operator=(ActiveOpGuard&&) = delete;

    private:
        OpenSslQuicConnection& self_;
    };

    [[nodiscard]] std::expected<void, IoError> open_and_prepare();
    [[nodiscard]] coro::Task<std::expected<void, IoError>> handshake();
    [[nodiscard]] coro::Task<std::expected<void, IoError>> wait_for_io();
    [[nodiscard]] std::expected<detail::SslPtr, QuicStreamError> open_stream();
    [[nodiscard]] coro::Task<std::expected<void, QuicStreamError>> write_request(ssl_st* stream,
                                                                                 std::span<const std::uint8_t> request);
    [[nodiscard]] coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> read_response(
        ssl_st* stream, std::size_t max_response_bytes);
    [[nodiscard]] QuicStreamError handle_write_failure(ssl_st* stream);
    [[nodiscard]] QuicStreamError connection_failed_error() const noexcept;
    [[nodiscard]] static bool is_connection_usable(const void* context) noexcept;
    void drive_events() noexcept;
    void finish_operation() noexcept;
    void teardown_now() noexcept;
    void fail_connection() noexcept;
    [[nodiscard]] std::string peer_label() const;

    domain::InetAddress address_;
    std::uint16_t port_{0};
    ConnectOptions connect_options_;
    TlsOptions tls_options_;
    QuicAppErrorCodes app_errors_;
    std::shared_ptr<const QuicContext> context_;
    // Declaration order guarantees reverse destruction: io_pump_ unregisters
    // poll before conn_ frees SSL, which precedes closing the borrowed fd_.
    support::UniqueFd fd_;
    detail::SslPtr conn_;
    ConnectionState state_{ConnectionState::CLOSED};
    coro::AsyncMutex connect_mutex_;
    std::size_t active_ops_{0};
    quic::IoPump io_pump_;
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONNECTION_H
