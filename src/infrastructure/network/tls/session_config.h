//
// net — shared TLS/QUIC per-session identity verification and ALPN helpers.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TLS_SESSION_CONFIG_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_TLS_SESSION_CONFIG_H

#include <expected>
#include <span>
#include <string>

#include <openssl/types.h>

#include "infrastructure/network/transport/io_error.h"

namespace domain {
class InetAddress;
}  // namespace domain

namespace net {
struct TlsOptions;
}  // namespace net

namespace net::detail {

/// How a TLS or QUIC session identifies its peer.
/// RFC 6066 §3 forbids an IP literal in SNI, so a literal is a verification
/// identity only, while a hostname is both SNI and verification identity.
struct VerificationIdentity {
    std::string name;
    bool is_literal{false};
};

/// Select the peer verification identity from explicit SNI options or the
/// dialed IP address.
[[nodiscard]] VerificationIdentity verification_identity(const TlsOptions& options, const domain::InetAddress& target);

/// Configure SNI (for hostnames only) and X.509 peer identity pinning.
[[nodiscard]] std::expected<void, IoError> apply_verification_identity(SSL* ssl, X509_VERIFY_PARAM* params,
                                                                       const VerificationIdentity& identity);

/// Configure offered ALPN protocols in OpenSSL wire format. Empty is a no-op.
[[nodiscard]] std::expected<void, IoError> apply_alpn(SSL* ssl, std::span<const unsigned char> protocols);

}  // namespace net::detail

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TLS_SESSION_CONFIG_H
