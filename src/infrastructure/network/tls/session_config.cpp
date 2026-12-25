#include "session_config.h"

#include <expected>
#include <limits>
#include <span>
#include <string>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <spdlog/spdlog.h>

#include "domain/network/inet_address.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/tls/openssl_error.hpp"
#include "infrastructure/network/transport/options.h"

namespace net::detail {

VerificationIdentity verification_identity(const TlsOptions& options, const domain::InetAddress& target) {
    if (options.sni_hostname.has_value() && !options.sni_hostname->empty()) {
        if (const auto literal = domain::InetAddress::parse(*options.sni_hostname)) {
            return {.name = literal->to_string(), .is_literal = true};
        }
        return {.name = *options.sni_hostname, .is_literal = false};
    }
    return {.name = target.to_string(), .is_literal = true};
}

std::expected<void, IoError> apply_verification_identity(SSL* ssl, X509_VERIFY_PARAM* params,
                                                         const VerificationIdentity& identity) {
    if (!identity.is_literal) {
        if (SSL_set_tlsext_host_name(ssl, identity.name.c_str()) != 1) {
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG(R"(Failed to set SNI "{}": {})", identity.name, ssl_errors());
            } else {
                ERR_clear_error();
            }
            return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
        }
        // OpenSSL 4 deprecates SSL_set1_host. A zero length means the name is NUL-terminated.
        if (X509_VERIFY_PARAM_set1_host(params, identity.name.c_str(), 0) != 1) {
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG(R"(Failed to set hostname verification for "{}": {})", identity.name, ssl_errors());
            } else {
                ERR_clear_error();
            }
            return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
        }
        return {};
    }
    if (X509_VERIFY_PARAM_set1_ip_asc(params, identity.name.c_str()) != 1) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG(R"(Failed to set IP verification for "{}": {})", identity.name, ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }
    return {};
}

std::expected<void, IoError> apply_alpn(SSL* ssl, const std::span<const unsigned char> protocols) {
    if (protocols.empty()) {
        return {};
    }
    if (protocols.size() > std::numeric_limits<unsigned int>::max() ||
        SSL_set_alpn_protos(ssl, protocols.data(), static_cast<unsigned int>(protocols.size())) != 0) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_set_alpn_protos failed: {}", ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }
    return {};
}

}  // namespace net::detail
