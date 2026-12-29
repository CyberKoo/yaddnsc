//
// net — OpenSSL QUIC socket/SSL transport setup and non-blocking handshake loop.
//

#include "ssl_setup.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <utility>

#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>

#include "domain/network/inet_address.h"
#include "infrastructure/network/address/socket_addr.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/quic/detail/openssl_access.h"
#include "infrastructure/network/quic/detail/ssl_error_log.h"
#include "infrastructure/network/tls/session_config.h"
#include "infrastructure/network/tls/ssl_handle.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_options.h"
#include "infrastructure/network/transport/socket_ops.h"

namespace net::quic::detail {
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

[[nodiscard]] bool check_ssl_step(const int rc, const char* op_name) {
    if (rc == 1) {
        return true;
    }
    clear_or_debug_ssl_error(op_name);
    return false;
}

}  // namespace

std::expected<QuicTransportHandle, IoError> prepare_quic_transport(const domain::InetAddress& address,
                                                                   const std::uint16_t port, const QuicContext* context,
                                                                   const ConnectOptions& connect_options,
                                                                   const TlsOptions& tls_options,
                                                                   const QuicOptions& quic_options) {
    if (context == nullptr) {
        SPDLOG_DEBUG("QUIC connection has no trust context (build one with QuicContext::create_from)");
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }

    auto opened = net::detail::open_udp_socket(address.get_family());
    if (!opened) {
        return std::unexpected(opened.error());
    }
    support::UniqueFd fd = std::move(*opened);

    if (connect_options.interface && !connect_options.interface->empty()) {
        if (auto bound = net::detail::bind_to_interface(fd.get(), *connect_options.interface); !bound) {
            return std::unexpected(bound.error());
        }
    }

    if (auto connected_udp = net::detail::connect_udp_socket(fd.get(), address, port); !connected_udp) {
        return std::unexpected(connected_udp.error());
    }

    const auto peer = SocketAddr::from_inet(address, port);
    if (!peer) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    const BioAddrPtr peer_bio_addr = to_bio_addr(*peer);
    if (!peer_bio_addr) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }

    net::detail::SslPtr ssl = net::detail::QuicOpenSslAccess::create_ssl(*context);
    if (!ssl) {
        clear_or_debug_ssl_error("QUIC SSL_new");
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }

    BIO* bio = BIO_new_dgram(fd.get(), BIO_NOCLOSE);
    if (bio == nullptr) {
        clear_or_debug_ssl_error("QUIC BIO_new_dgram");
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    SSL_set_bio(ssl.get(), bio, bio);

    const int incoming_policy = quic_options.incoming_streams == QuicIncomingStreamPolicy::ACCEPT
                                    ? SSL_INCOMING_STREAM_POLICY_ACCEPT
                                    : SSL_INCOMING_STREAM_POLICY_REJECT;
    if (!check_ssl_step(SSL_set1_initial_peer_addr(ssl.get(), peer_bio_addr.get()), "SSL_set1_initial_peer_addr") ||
        !check_ssl_step(SSL_set_blocking_mode(ssl.get(), 0), "SSL_set_blocking_mode") ||
        !check_ssl_step(SSL_set_default_stream_mode(ssl.get(), SSL_DEFAULT_STREAM_MODE_NONE),
                        "SSL_set_default_stream_mode") ||
        !check_ssl_step(
            SSL_set_incoming_stream_policy(ssl.get(), incoming_policy, quic_options.incoming_stream_reject_code),
            "SSL_set_incoming_stream_policy")) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
#ifdef SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT
    if (!check_ssl_step(SSL_set_event_handling_mode(ssl.get(), SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT),
                        "SSL_set_event_handling_mode")) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
#endif
    if (auto identified = net::detail::apply_verification_identity(
            ssl.get(), SSL_get0_param(ssl.get()), net::detail::verification_identity(tls_options, address));
        !identified) {
        return std::unexpected(identified.error());
    }
    if (auto offered = net::detail::apply_alpn(ssl.get(), tls_options.alpn_proto); !offered) {
        return std::unexpected(offered.error());
    }

    return QuicTransportHandle{std::move(fd), std::move(ssl)};
}

}  // namespace net::quic::detail
