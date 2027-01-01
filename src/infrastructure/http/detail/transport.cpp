//
// http — name resolution and stream connection shared by the clients.
//

#include "transport.h"

#include <expected>
#include <optional>
#include <string>
#include <utility>

#include "coro/task.hpp"
#include "domain/error/dns_error_info.h"
#include "infrastructure/http/detail/protocol_negotiation.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/factory/default_stream_factory.h"
#include "infrastructure/network/transport/dial.hpp"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "support/fmt.hpp"

namespace http {
namespace {

[[nodiscard]] Error dial_error(const std::string_view host, const net::DialFailure failure) {
    if (failure.empty) {
        return {ErrorCode::CONNECT_FAILED, "no address to connect to"};
    }
    if (failure.timed_out) {
        return {ErrorCode::CONNECT_FAILED, fmt::format(R"(Connection to "{}" timed out)", host)};
    }
    if (failure.error == net::IoError::TLS_HANDSHAKE_FAILED) {
        return {ErrorCode::TLS_HANDSHAKE_FAILED, fmt::format(R"(TLS handshake with "{}" failed)", host)};
    }
    return connect_error(host);
}

}  // namespace

coro::Task<std::expected<std::vector<domain::InetAddress>, Error>> resolve_host(std::string host,
                                                                                const Options& options) {
    if (const auto literal = domain::InetAddress::parse(host)) {
        co_return std::vector<domain::InetAddress>{*literal};
    }
    if (!options.resolve) {
        co_return std::unexpected(Error{ErrorCode::RESOLVE_FAILED, "no hostname resolver configured"});
    }
    auto resolved = co_await options.resolve(std::move(host), options.address_family);
    if (!resolved) {
        co_return std::unexpected(Error{ErrorCode::RESOLVE_FAILED, std::move(resolved.error().message)});
    }
    co_return std::move(*resolved);
}

coro::Task<std::expected<std::unique_ptr<net::Stream>, Error>> connect_stream(
    const std::string_view scheme, const std::string_view host, const std::span<const domain::InetAddress> addresses,
    const std::uint16_t port, const Options& options) {
    const bool tls = scheme == "https";
    net::DefaultStreamFactory fallback;
    net::StreamFactory& factory = options.factory != nullptr ? *options.factory : fallback;
    auto tls_options = detail::effective_tls_options(scheme, host, options);
    if (!tls_options.has_value()) {
        co_return std::unexpected(std::move(tls_options.error()));
    }

    auto dialed = co_await net::dial_first(addresses, options.connect_timeout, [&](const domain::InetAddress& address) {
        return tls ? factory.create_tls(address, port, options.connect, *tls_options, options.tls_context)
                   : factory.create_tcp(address, port, options.connect);
    });
    if (!dialed) {
        co_return std::unexpected(dial_error(host, dialed.error()));
    }
    co_return std::move(*dialed);
}

}  // namespace http
