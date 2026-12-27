//
// http — request building for the client.
//

#include "wire_request.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <system_error>

#include <yaddnsc/util/string_util.hpp>

#include "infrastructure/http/protocol/field_chars.hpp"
#include "infrastructure/http/protocol/field_names.h"
#include "infrastructure/http/types.h"
#include "support/fmt.hpp"
#include "support/uri/uri.h"

namespace http {
namespace {

/// The client owns these header fields: a user-supplied copy is discarded.
[[nodiscard]] bool is_managed_header(const std::string_view name) noexcept {
    return yaddnsc::util::iequals(name, protocol::field::HOST) ||
           yaddnsc::util::iequals(name, protocol::field::CONTENT_LENGTH) ||
           yaddnsc::util::iequals(name, protocol::field::CONTENT_TYPE) ||
           yaddnsc::util::iequals(name, protocol::field::CONNECTION) ||
           yaddnsc::util::iequals(name, protocol::field::USER_AGENT) ||
           yaddnsc::util::iequals(name, protocol::field::TRANSFER_ENCODING) ||
           yaddnsc::util::iequals(name, protocol::field::TRAILER) ||
           yaddnsc::util::iequals(name, protocol::field::UPGRADE);
}

/// RFC 9112 §3.2: the target is origin-form ("/..."), or "*" for a server-wide
/// request. Anything else would be a different request form than this client
/// ever sends.
[[nodiscard]] bool is_request_target(const std::string_view target) noexcept {
    if (target == "*") {
        return true;
    }
    if (target.empty() || target.front() != '/') {
        return false;
    }
    return std::ranges::none_of(target, [](const char character) {
        const auto value = static_cast<unsigned char>(character);
        return value <= 0x20 || value == 0x7f;
    });
}

enum class RequestField { OTHER, HOST, CONNECTION, CONTENT_LENGTH, TRANSFER_ENCODING, TRAILER, UPGRADE };

struct RequestFieldState {
    std::size_t hosts = 0;
    std::size_t connections = 0;
    std::optional<std::size_t> content_length;
};

[[nodiscard]] RequestField classify_request_field(const std::string_view name) noexcept {
    if (yaddnsc::util::iequals(name, protocol::field::HOST)) {
        return RequestField::HOST;
    }
    if (yaddnsc::util::iequals(name, protocol::field::CONNECTION)) {
        return RequestField::CONNECTION;
    }
    if (yaddnsc::util::iequals(name, protocol::field::CONTENT_LENGTH)) {
        return RequestField::CONTENT_LENGTH;
    }
    if (yaddnsc::util::iequals(name, protocol::field::TRANSFER_ENCODING)) {
        return RequestField::TRANSFER_ENCODING;
    }
    if (yaddnsc::util::iequals(name, protocol::field::TRAILER)) {
        return RequestField::TRAILER;
    }
    if (yaddnsc::util::iequals(name, protocol::field::UPGRADE)) {
        return RequestField::UPGRADE;
    }
    return RequestField::OTHER;
}

}  // namespace

std::uint16_t default_port(const std::string_view scheme) noexcept {
    return scheme == "https" ? 443 : 80;
}

std::uint16_t effective_port(const support::Uri& uri) noexcept {
    return static_cast<std::uint16_t>(uri.get_port() > 0 ? uri.get_port() : default_port(uri.get_schema()));
}

std::string make_host_header(const std::string_view scheme, const std::string_view host, const std::uint16_t port) {
    const bool is_ipv6 = host.find(':') != std::string_view::npos;
    if (port == default_port(scheme)) {
        return is_ipv6 ? fmt::format("[{}]", host) : std::string(host);
    }
    return is_ipv6 ? fmt::format("[{}]:{}", host, port) : fmt::format("{}:{}", host, port);
}

std::string make_target(const support::Uri& uri) {
    return uri.target();
}

std::expected<void, Error> validate_request(const Request& request) {
    for (const auto& [name, value] : request.headers) {
        if (!protocol::is_token(name) || !protocol::is_field_value(value)) {
            return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "invalid HTTP request header"});
        }
        if (yaddnsc::util::iequals(name, protocol::field::UPGRADE)) {
            return std::unexpected(Error{ErrorCode::UNSUPPORTED_PROTOCOL, "HTTP protocol upgrade is not supported"});
        }
        if (yaddnsc::util::iequals(name, protocol::field::TRANSFER_ENCODING) ||
            yaddnsc::util::iequals(name, protocol::field::TRAILER)) {
            return std::unexpected(
                Error{ErrorCode::INVALID_REQUEST, "request transfer coding and trailers are not supported"});
        }
    }
    if (!protocol::is_field_value(request.content_type)) {
        return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "invalid HTTP Content-Type"});
    }
    return {};
}

std::expected<void, Error> validate_wire_request(const protocol::WireRequest& wire) {
    if (!is_request_target(wire.target)) {
        return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "invalid HTTP request target"});
    }

    RequestFieldState state;
    for (const auto& [name, value] : wire.headers) {
        const auto field = classify_request_field(name);
        if (!protocol::is_token(name) || !protocol::is_field_value(value) ||
            (field == RequestField::CONNECTION && !protocol::valid_token_list(value))) {
            return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "invalid HTTP request header"});
        }
        switch (field) {
            case RequestField::UPGRADE:
                return std::unexpected(
                    Error{ErrorCode::UNSUPPORTED_PROTOCOL, "HTTP protocol upgrade is not supported"});
            case RequestField::CONNECTION:
                if (protocol::has_token(value, "upgrade")) {
                    return std::unexpected(
                        Error{ErrorCode::UNSUPPORTED_PROTOCOL, "HTTP protocol upgrade is not supported"});
                }
                ++state.connections;
                break;
            case RequestField::TRANSFER_ENCODING:
            case RequestField::TRAILER:
                return std::unexpected(
                    Error{ErrorCode::INVALID_REQUEST, "request transfer coding and trailers are not supported"});
            case RequestField::HOST:
                ++state.hosts;
                break;
            case RequestField::CONTENT_LENGTH: {
                if (state.content_length) {
                    return std::unexpected(
                        Error{ErrorCode::INVALID_REQUEST, "conflicting HTTP framing or routing headers"});
                }
                std::size_t parsed{};
                const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (value.empty() || ec != std::errc{} || ptr != value.data() + value.size()) {
                    return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "invalid HTTP Content-Length"});
                }
                state.content_length = parsed;
                break;
            }
            case RequestField::OTHER:
                break;
        }
    }
    if (state.hosts > 1 || state.connections > 1 ||
        (state.content_length && *state.content_length != (wire.body ? wire.body->size() : 0))) {
        return std::unexpected(Error{ErrorCode::INVALID_REQUEST, "conflicting HTTP framing or routing headers"});
    }
    return {};
}

bool closes_connection(const Options& options) noexcept {
    return !options.keep_alive;
}

protocol::WireRequest build_wire_request(const Request& request, const std::string_view scheme,
                                         const std::string_view host, const std::uint16_t port, const Options& options,
                                         const bool force_close) {
    protocol::WireRequest wire{
        .method = request.method,
        .version = options.version,
        .target = {},
        .headers = {},
        .body = request.body,
    };
    for (const auto& [name, value] : request.headers) {
        if (!is_managed_header(name)) {
            wire.headers.emplace(name, value);
        }
    }

    const bool close_conn = force_close || closes_connection(options);
    wire.headers.emplace("Host", make_host_header(scheme, host, port));
    if (options.version == HttpVersion::V1_0) {
        wire.headers.emplace("Connection", close_conn ? "close" : "keep-alive");
    } else if (close_conn) {
        wire.headers.emplace("Connection", "close");
    }
    if (!options.user_agent.empty()) {
        wire.headers.emplace("User-Agent", options.user_agent);
    }
    if (request.body.has_value()) {
        wire.headers.emplace("Content-Length", std::to_string(request.body->size()));
        if (!request.content_type.empty()) {
            wire.headers.emplace("Content-Type", request.content_type);
        }
    }
    return wire;
}

std::expected<protocol::WireRequest, Error> build_validated_wire_request(
    const Request& request, const std::string_view scheme, const std::string_view host, const std::uint16_t port,
    std::string target, const Options& options, const bool force_close) {
    if (auto valid = validate_request(request); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    auto wire = build_wire_request(request, scheme, host, port, options, force_close);
    wire.target = std::move(target);
    if (auto valid = validate_wire_request(wire); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    return wire;
}

std::string make_absolute_url(const std::string_view scheme, const std::string_view host, const std::uint16_t port,
                              const std::string_view target) {
    const bool ipv6 = host.find(':') != std::string_view::npos;
    return fmt::format("{}://{}{}{}:{}{}", scheme, ipv6 ? "[" : "", host, ipv6 ? "]" : "", port, target);
}

}  // namespace http
