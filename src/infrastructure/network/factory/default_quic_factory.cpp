#include "default_quic_factory.h"

#include <cstdint>
#include <memory>
#include <utility>

#include "infrastructure/network/quic/connection.h"

namespace net {

std::unique_ptr<QuicConnection> DefaultQuicConnectionFactory::create_quic(
    const domain::InetAddress address, const std::uint16_t port, const ConnectOptions& options,
    const TlsOptions& tls_options, std::shared_ptr<const QuicContext> quic_context,
    const QuicAppErrorCodes& app_errors) {
    return std::make_unique<OpenSslQuicConnection>(address, port, std::move(quic_context), options, tls_options,
                                                   app_errors);
}

}  // namespace net
