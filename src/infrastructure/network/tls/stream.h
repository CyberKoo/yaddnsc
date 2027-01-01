//
// net — TlsStream: a TLS byte stream over the coroutine runtime.
//
// Owns a TcpStream plus an OpenSSL session. Every SSL_* call that reports
// WANT_READ / WANT_WRITE parks the coroutine on the socket direction OpenSSL
// asked for, so the handshake and the data path are checkpoint-cancellable like
// any other await. No timeout parameter: a deadline is the caller's cancel scope.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TLS_STREAM_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TLS_STREAM_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

#include "coro/task.hpp"
#include "domain/network/inet_address.h"
#include "infrastructure/network/tls/ssl_handle.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/step_stream.h"
#include "infrastructure/network/transport/stream.h"
#include "infrastructure/network/transport/tcp_stream.h"

namespace net {

class TlsContext;

/// A TLS byte stream over TCP.
///
/// Targets are already-resolved addresses (see TcpStream). SNI and certificate
/// verification use `TlsOptions::sni_hostname` when set, otherwise the target's
/// IP literal: verification is then against the IP, and no SNI is sent because
/// RFC 6066 §3 forbids an IP literal there.
///
/// The trust material is an immutable TlsContext built off the loop and injected
/// here; the stream never reads a CA bundle. A null context fails closed at the
/// first connect, so the composition root must supply one.
///
/// Ownership: the stream owns the TCP socket and the SSL session, released by
/// close() or destruction (SSL_free before the fd it borrows is closed), and
/// borrows the shared TlsContext.
/// Non-movable, so `this` stays valid for every Task the stream returns.
/// Thread safety: not thread-safe and not concurrent-safe.
class TlsStream final : public Stream {
public:
    TlsStream(domain::InetAddress address, std::uint16_t port, std::shared_ptr<const TlsContext> context,
              ConnectOptions options = {}, TlsOptions tls_options = {});

    ~TlsStream() noexcept override;

    TlsStream(const TlsStream&) = delete;
    TlsStream& operator=(const TlsStream&) = delete;
    TlsStream(TlsStream&&) = delete;
    TlsStream& operator=(TlsStream&&) = delete;

    [[nodiscard]] coro::Task<std::expected<void, IoError>> ensure_connected() override;
    [[nodiscard]] coro::Task<std::expected<std::size_t, IoError>> read_some(std::span<std::uint8_t> buf) override;
    [[nodiscard]] coro::Task<std::expected<void, IoError>> read_exact(std::span<std::uint8_t> buf) override;
    [[nodiscard]] coro::Task<std::expected<void, IoError>> send_all(std::span<const std::uint8_t> data) override;
    void close() noexcept override;
    [[nodiscard]] bool connected() const noexcept override;
    [[nodiscard]] std::string_view negotiated_alpn() const noexcept override;
    [[nodiscard]] StepStream* as_step_stream() noexcept override;

private:
    enum class ConnectionState { CLOSED, HANDSHAKING, ESTABLISHED, FAILED };

    class StepAdapter final : public StepStream {
    public:
        explicit StepAdapter(TlsStream& owner) noexcept : owner_(owner) {}

        [[nodiscard]] StepResult try_read(std::span<std::uint8_t> buf) noexcept override {
            return owner_.step_read(buf);
        }

        [[nodiscard]] StepResult try_write(std::span<const std::uint8_t> data) noexcept override {
            return owner_.step_write(data);
        }

        [[nodiscard]] coro::Task<std::expected<void, IoError>> wait_ready(bool want_read, bool want_write) override {
            return owner_.step_wait_ready(want_read, want_write);
        }

        void close() noexcept override { owner_.close(); }

        [[nodiscard]] bool connected() const noexcept override { return owner_.connected(); }

    private:
        TlsStream& owner_;
    };

    [[nodiscard]] std::expected<void, IoError> prepare_session();
    [[nodiscard]] coro::Task<std::expected<void, IoError>> handshake();

    template<typename SslCall>
    [[nodiscard]] coro::Task<std::expected<int, IoError>> drive_ssl(SslCall ssl_call, bool eof_is_end_of_stream,
                                                                    IoError failure_error, const char* op_name);

    [[nodiscard]] StepResult step_read(std::span<std::uint8_t> buf) noexcept;
    [[nodiscard]] StepResult step_write(std::span<const std::uint8_t> data) noexcept;
    [[nodiscard]] coro::Task<std::expected<void, IoError>> step_wait_ready(bool want_read, bool want_write);

    [[nodiscard]] std::string peer_label() const;

    TcpStream tcp_;
    TlsOptions tls_options_;
    std::shared_ptr<const TlsContext> context_;
    detail::SslPtr ssl_;
    std::string negotiated_alpn_;
    StepAdapter step_adapter_{*this};
    ConnectionState state_{ConnectionState::CLOSED};
};

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TLS_STREAM_H
