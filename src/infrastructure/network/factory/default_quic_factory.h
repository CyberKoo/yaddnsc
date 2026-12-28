#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_FACTORY_DEFAULT_QUIC_FACTORY_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_FACTORY_DEFAULT_QUIC_FACTORY_H

#include <cstdint>
#include <memory>

#include "domain/network/inet_address.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "infrastructure/network/transport/quic_options.h"

#include "config_cmake.h"

namespace net {

class QuicContext;

#if YADDNSC_HAS_QUIC

/// Production QUIC factory returning OpenSslQuicConnection instances.
/// Loop-thread only, like QuicConnectionFactory.
class DefaultQuicConnectionFactory final : public QuicConnectionFactory {
public:
    [[nodiscard]] std::unique_ptr<QuicConnection> create_quic(domain::InetAddress address, std::uint16_t port,
                                                              const ConnectOptions& options,
                                                              const TlsOptions& tls_options,
                                                              std::shared_ptr<const QuicContext> quic_context,
                                                              const QuicOptions& quic_options = {}) override;
};

#endif  // YADDNSC_HAS_QUIC

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_FACTORY_DEFAULT_QUIC_FACTORY_H
