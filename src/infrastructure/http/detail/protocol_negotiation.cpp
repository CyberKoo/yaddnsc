#include "infrastructure/http/detail/protocol_negotiation.h"

#include <array>
#include <utility>

#include <spdlog/spdlog.h>

#include "infrastructure/http/detail/h1_connection.h"
#include "infrastructure/http/detail/pooled_connection.h"
#include "infrastructure/http/detail/wire_request.h"
#include "infrastructure/http/h2/connection.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/transport/dial.hpp"
#include "infrastructure/network/transport/stream.h"

namespace http::detail {

namespace {

constexpr std::array<unsigned char, 12> ALPN_H2_AND_H1 = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
constexpr std::array<unsigned char, 3> ALPN_H2_ONLY = {2, 'h', '2'};

}  // namespace

std::expected<net::TlsOptions, Error> effective_tls_options(const std::string_view scheme, const std::string_view host,
                                                            const Options& options) {
    if (options.version == HttpVersion::V2 && (scheme != "https" || !options.h2_runtime)) {
        return std::unexpected(
            Error{ErrorCode::UNSUPPORTED_PROTOCOL, "HTTP/2 requires HTTPS and a loaded libnghttp2 runtime"});
    }
    if (scheme != "https") {
        return net::TlsOptions{};
    }
    net::TlsOptions tls = net::resolve_sni(options.tls, host);
    if (tls.alpn_proto.empty() && options.h2_runtime != nullptr) {
        if (options.version == HttpVersion::AUTO) {
            tls.alpn_proto.assign(ALPN_H2_AND_H1.begin(), ALPN_H2_AND_H1.end());
        } else if (options.version == HttpVersion::V2) {
            tls.alpn_proto.assign(ALPN_H2_ONLY.begin(), ALPN_H2_ONLY.end());
        }
    }
    return tls;
}

std::expected<std::shared_ptr<PooledConnection>, Error> make_negotiated_connection(
    std::unique_ptr<net::Stream> stream, const Origin& origin, const Options& options,
    const std::chrono::seconds idle_timeout) {
    const bool allow_h2 = options.version == HttpVersion::AUTO || options.version == HttpVersion::V2;
    const bool negotiated_h2 = origin.scheme == "https" && stream != nullptr && stream->negotiated_alpn() == "h2";
    if (negotiated_h2) {
        if (!allow_h2 || options.h2_runtime == nullptr) {
            stream->close();
            return std::unexpected(
                Error{ErrorCode::UNSUPPORTED_PROTOCOL, "Peer negotiated HTTP/2 but HTTP/2 is not enabled"});
        }
        auto h2 = H2Connection::create(std::move(stream), options.tls_context, options.h2_runtime, origin.scheme,
                                       make_host_header(origin.scheme, origin.host, origin.port), idle_timeout);
        if (!h2.has_value()) {
            return std::unexpected(std::move(h2.error()));
        }
        SPDLOG_DEBUG("HTTP/2 connection established to {}:{}", origin.host, origin.port);
        return std::shared_ptr<PooledConnection>(std::move(*h2));
    }

    if (options.version == HttpVersion::V2) {
        if (stream != nullptr) {
            stream->close();
        }
        return std::unexpected(Error{ErrorCode::UNSUPPORTED_PROTOCOL, "Peer did not negotiate HTTP/2 via ALPN"});
    }

    if (logging::level_enabled(spdlog::level::debug)) {
        const auto alpn = stream != nullptr ? stream->negotiated_alpn() : std::string_view{};
        const auto version_label = options.version == HttpVersion::V1_0 ? "HTTP/1.0" : "HTTP/1.1";
        if (origin.scheme == "https" && options.h2_runtime != nullptr && allow_h2) {
            SPDLOG_DEBUG("{} connection established to {}:{}, ALPN {}", version_label, origin.host, origin.port,
                         alpn.empty() ? "none" : alpn);
        } else {
            SPDLOG_DEBUG("{} connection established to {}:{}", version_label, origin.host, origin.port);
        }
    }
    return std::shared_ptr<PooledConnection>(
        std::make_shared<H1Connection>(std::move(stream), options.tls_context, idle_timeout));
}

}  // namespace http::detail
