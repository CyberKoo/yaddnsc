//
// net — synchronous OpenSSL QUIC socket/SSL transport handle and setup.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_SSL_SETUP_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_SSL_SETUP_H

#include <cstdint>
#include <expected>
#include <utility>

#include "domain/network/inet_address.h"
#include "infrastructure/network/tls/ssl_handle.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_options.h"
#include "support/platform/fd.hpp"

#include "config_cmake.h"

struct ssl_st;

namespace net {

class QuicContext;

#if YADDNSC_HAS_QUIC
namespace quic::detail {

/// Move-only RAII owner of a connected UDP socket and the OpenSSL QUIC client
/// handle that borrows it via `BIO_NOCLOSE`. Enforces freeing `ssl_` before
/// closing `fd_` across reset, move-assignment, and destruction.
class QuicTransportHandle {
public:
    QuicTransportHandle() noexcept = default;

    QuicTransportHandle(support::UniqueFd fd, net::detail::SslPtr ssl) noexcept
        : fd_(std::move(fd)), ssl_(std::move(ssl)) {}

    QuicTransportHandle(QuicTransportHandle&& other) noexcept
        : fd_(std::move(other.fd_)), ssl_(std::move(other.ssl_)) {}

    QuicTransportHandle& operator=(QuicTransportHandle&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::move(other.fd_);
            ssl_ = std::move(other.ssl_);
        }
        return *this;
    }

    ~QuicTransportHandle() noexcept { reset(); }

    QuicTransportHandle(const QuicTransportHandle&) = delete;
    QuicTransportHandle& operator=(const QuicTransportHandle&) = delete;

    void reset() noexcept {
        ssl_.reset();
        fd_.reset();
    }

    [[nodiscard]] explicit operator bool() const noexcept { return ssl_ != nullptr && static_cast<bool>(fd_); }

    [[nodiscard]] ssl_st* ssl() const noexcept { return ssl_.get(); }

    [[nodiscard]] int fd() const noexcept { return fd_.get(); }

private:
    support::UniqueFd fd_;
    net::detail::SslPtr ssl_;
};

/// Open and connect a UDP socket and configure a non-blocking OpenSSL QUIC
/// client SSL handle ready for handshake.
[[nodiscard]] std::expected<QuicTransportHandle, IoError> prepare_quic_transport(
    const domain::InetAddress& address, std::uint16_t port, const QuicContext* context,
    const ConnectOptions& connect_options, const TlsOptions& tls_options, const QuicOptions& quic_options);

}  // namespace quic::detail
#endif  // YADDNSC_HAS_QUIC

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_SSL_SETUP_H
