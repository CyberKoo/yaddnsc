//
// net — TlsContext implementation.
//

#include "context.h"

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <openssl/err.h>
#include <openssl/prov_ssl.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <spdlog/spdlog.h>

#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/tls/cert_util.h"
#include "infrastructure/network/tls/openssl_error.hpp"
#include "infrastructure/network/tls/trust_store.h"
#include "infrastructure/network/transport/options.h"

namespace net {
namespace {

[[nodiscard]] const std::optional<std::string>& resolve_ca_bundle(const TlsTrustOptions& options) {
    if (options.ca_bundle) {
        return options.ca_bundle;
    }
    return net::cert::discover_ca_bundle();
}

}  // namespace

TlsContext::TlsContext(ConstructionKey, detail::SslCtxPtr context) : context_(std::move(context)) {}

std::expected<std::shared_ptr<const TlsContext>, IoError> TlsContext::create(const TlsTrustOptions& options) {
    if (options.ca_bundle && options.ca_bundle->find('\0') != std::string::npos) {
        SPDLOG_DEBUG("TLS CA bundle path contains a NUL byte");
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (options.ca_dir && options.ca_dir->find('\0') != std::string::npos) {
        SPDLOG_DEBUG("TLS CA directory path contains a NUL byte");
        return std::unexpected(IoError::CONNECTION_FAILED);
    }

    detail::SslCtxPtr context{SSL_CTX_new(TLS_client_method())};
    if (!context) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_CTX_new failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(context.get(), TLS1_3_VERSION) != 1) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("Failed to restrict TLS versions: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::CONNECTION_FAILED);
    }

    if (!options.verify_peer) {
        SSL_CTX_set_verify(context.get(), SSL_VERIFY_NONE, nullptr);
        return std::make_shared<TlsContext>(ConstructionKey{}, std::move(context));
    }

    SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
    if (!options.ca_bundle && options.ca_dir) {
        X509_STORE* store = SSL_CTX_get_cert_store(context.get());
        if (store == nullptr || !detail::load_trust_directory(*store, *options.ca_dir).has_value()) {
            SPDLOG_DEBUG("Failed to snapshot TLS CA directory '{}'", *options.ca_dir);
            return std::unexpected(IoError::CONNECTION_FAILED);
        }
        return std::make_shared<TlsContext>(ConstructionKey{}, std::move(context));
    }

    const std::optional<std::string>& bundle = resolve_ca_bundle(options);
    if (bundle) {
        if (SSL_CTX_load_verify_locations(context.get(), bundle->c_str(), nullptr) != 1) {
            if (logging::level_enabled(spdlog::level::debug)) {
                SPDLOG_DEBUG("Failed to load CA bundle from '{}': {}", *bundle, detail::ssl_errors());
            } else {
                ERR_clear_error();
            }
            return std::unexpected(IoError::CONNECTION_FAILED);
        }
    } else {
        X509_STORE* store = SSL_CTX_get_cert_store(context.get());
        const auto directories = detail::discover_ca_directories();
        bool loaded = store != nullptr;
        if (loaded && directories) {
            loaded = !directories->empty();
            for (const auto& directory : *directories) {
                loaded = loaded && detail::load_trust_directory(*store, directory).has_value();
            }
        } else if (loaded) {
            loaded = detail::load_trust_directory(*store, X509_get_default_cert_dir()).has_value();
        }
        if (!loaded) {
            SPDLOG_DEBUG("No usable TLS trust snapshot available; verification stays fail-closed");
            return std::unexpected(IoError::CONNECTION_FAILED);
        }
        if (directories) {
            SPDLOG_INFO("Using TLS trust directory from SSL_CERT_DIR");
        } else {
            SPDLOG_DEBUG("No TLS CA bundle discovered; snapshotted OpenSSL default certificate directory");
        }
    }

    return std::make_shared<TlsContext>(ConstructionKey{}, std::move(context));
}

}  // namespace net
