//
// net — OpenSslQuicConnection: OpenSSL >= 3.2 QUIC client implementation.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONNECTION_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONNECTION_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "coro/async_mutex.hpp"
#include "coro/task.hpp"
#include "domain/network/inet_address.h"
#include "infrastructure/network/quic/detail/ssl_setup.h"
#include "infrastructure/network/quic/detail/stream_registry.h"
#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/quic/io_pump.h"
#include "infrastructure/network/tls/ssl_handle.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "infrastructure/network/transport/quic_options.h"
#include "infrastructure/network/transport/quic_stream.h"

#include "config_cmake.h"

struct ssl_st;

namespace net {

class QuicContext;

#if YADDNSC_HAS_QUIC

class OpenSslQuicStream;

/// Non-blocking OpenSSL QUIC client connection backed by a UDP socket.
///
/// Ownership: owns its UDP socket and OpenSSL QUIC handle; `close()` terminates
/// the current session and releases resources in safe order (stream SSLs before
/// connection SSL before fd), deferring actual teardown while operations are
/// still active. This connection MUST outlive every `OpenSslQuicStream` created
/// from it and every pending connection or stream operation; violating this
/// terminates in production, with an assertion in Debug.
/// Thread safety: loop thread only; supports multiple concurrent bidirectional
/// and unidirectional streams on one connection.
class OpenSslQuicConnection final : public QuicConnection {
public:
    OpenSslQuicConnection(domain::InetAddress address, std::uint16_t port, std::shared_ptr<const QuicContext> context,
                          ConnectOptions options = {}, TlsOptions tls_options = {}, QuicOptions quic_options = {});

    ~OpenSslQuicConnection() noexcept override;

    OpenSslQuicConnection(const OpenSslQuicConnection&) = delete;
    OpenSslQuicConnection& operator=(const OpenSslQuicConnection&) = delete;
    OpenSslQuicConnection(OpenSslQuicConnection&&) = delete;
    OpenSslQuicConnection& operator=(OpenSslQuicConnection&&) = delete;

    [[nodiscard]] coro::Task<std::expected<void, IoError>> ensure_connected() override;

    [[nodiscard]] coro::Task<std::expected<std::unique_ptr<QuicStream>, QuicStreamError>> open_stream(
        QuicStreamType type) override;

    [[nodiscard]] coro::Task<std::expected<std::unique_ptr<QuicStream>, QuicStreamError>> accept_stream() override;

    void close() noexcept override;

    [[nodiscard]] bool connected() const noexcept override;

    [[nodiscard]] std::string_view selected_alpn() const noexcept override;

    /// Number of peer-initiated streams currently queued by OpenSSL for
    /// `accept_stream()`. Returns 0 when disconnected.
    [[nodiscard]] std::size_t pending_incoming_stream_count() const noexcept;

    /// Number of currently active (registered, open) streams on this connection.
    [[nodiscard]] std::size_t active_stream_count() const noexcept { return registry_.active_count(); }

    /// Remaining locally initiable streams permitted by the peer's current
    /// MAX_STREAMS limit, or std::nullopt when disconnected or unsupported by
    /// the linked OpenSSL version.
    [[nodiscard]] std::optional<std::uint64_t> available_streams(QuicStreamType type) const noexcept;

private:
    friend class OpenSslQuicStream;

    enum class ConnectionState : std::uint8_t { CLOSED, HANDSHAKING, ESTABLISHED, CLOSING, FAILED };

    /// Tracks an active handshake, open, accept, or stream I/O operation so
    /// `close()` defers teardown until every in-flight operation unwinds.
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

    [[nodiscard]] coro::Task<std::expected<void, IoError>> wait_for_io();
    [[nodiscard]] coro::Task<std::expected<void, IoError>> drive_handshake(std::string_view peer_label);
    [[nodiscard]] std::unique_ptr<QuicStream> wrap_stream(detail::SslPtr raw_stream, bool is_local);
    [[nodiscard]] std::optional<std::uint64_t> close_app_error() const noexcept;
    [[nodiscard]] QuicStreamError connection_failed_error(
        std::optional<std::uint64_t> stream_id = std::nullopt) const noexcept;
    [[nodiscard]] QuicStreamError classify_stream_failure(ssl_st* stream, quic::StreamDirection dir,
                                                          std::uint64_t stream_id) const noexcept;
    [[nodiscard]] QuicStreamError classify_conclude_failure(ssl_st* stream, std::uint64_t stream_id) const noexcept;

    [[nodiscard]] const QuicAppErrorCodes& app_errors() const noexcept { return quic_options_.app_errors; }

    [[nodiscard]] static bool is_connection_usable(const void* context) noexcept;
    void drive_events() noexcept;
    void flush_if_write_desired() noexcept;
    void wake_io() noexcept;
    void finish_operation() noexcept;
    void teardown_now() noexcept;
    void fail_connection() noexcept;
    void mark_connection_failed(std::optional<std::uint64_t> app_code) noexcept;
    [[nodiscard]] bool observe_connection_closed() noexcept;
    [[nodiscard]] bool check_connected() noexcept;

    void attach_stream(std::uint64_t id, quic::detail::ManagedStream& stream);
    void on_stream_destroyed() noexcept;
    void unregister_stream(std::uint64_t id, const quic::detail::ManagedStream& stream) noexcept;
    void release_stale_failed_stream() noexcept;
    [[nodiscard]] std::string peer_label() const;

    domain::InetAddress address_;
    std::uint16_t port_{0};
    ConnectOptions connect_options_;
    TlsOptions tls_options_;
    QuicOptions quic_options_;
    std::shared_ptr<const QuicContext> context_;
    // Declaration order guarantees reverse destruction: io_pump_ unregisters
    // poll before registry_ and transport_ release SSL/UDP handles.
    quic::detail::QuicTransportHandle transport_;
    ConnectionState state_{ConnectionState::CLOSED};
    std::optional<std::uint64_t> last_close_app_error_{};
    coro::AsyncMutex connect_mutex_;
    std::uint64_t close_epoch_{0};
    std::size_t pending_connects_{0};
    std::size_t active_ops_{0};
    quic::detail::StreamRegistry registry_;
    quic::IoPump io_pump_;
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_CONNECTION_H
