//
// http — public value types, limits and options.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_TYPES_H
#define YADDNSC_INFRASTRUCTURE_HTTP_TYPES_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "domain/network/address_family.h"
#include "infrastructure/http/h2_runtime.h"
#include "infrastructure/http/protocol/types.h"
#include "infrastructure/network/address/host_resolver.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/stream.h"

namespace http {

/// An outgoing HTTP request.
struct Request {
    Method method{Method::GET};
    std::multimap<std::string, std::string> headers{};
    std::optional<std::string> body{};
    std::string content_type{};
    bool replay_safe{false};

    void set_body(const std::string_view text) { body.emplace(text); }

    void set_body(const std::span<const std::uint8_t> bytes) {
        body.emplace(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
};

/// An HTTP origin (scheme, host, effective port).
struct Origin {
    std::string scheme;
    std::string host;
    std::uint16_t port{0};
};

/// An immutable incoming HTTP response.
///
/// Ownership: owns status, headers, trailers, and body; views returned by
/// text()/bytes()/first_header() stay valid for the lifetime of the Response.
class Response {
public:
    Response(int status_code, std::string body, std::multimap<std::string, std::string> response_headers,
             std::multimap<std::string, std::string> response_trailers = {})
        : status_(status_code), headers_(std::move(response_headers)), trailers_(std::move(response_trailers)),
          body_(std::move(body)) {}

    [[nodiscard]] int status() const noexcept { return status_; }

    [[nodiscard]] const std::multimap<std::string, std::string>& headers() const noexcept { return headers_; }

    /// Trailer fields received after a chunked body.
    [[nodiscard]] const std::multimap<std::string, std::string>& trailers() const noexcept { return trailers_; }

    /// Case-insensitive lookup of the first response header matching `name`.
    [[nodiscard]] std::optional<std::string_view> first_header(std::string_view name) const noexcept;

    /// The body as text (no encoding conversion).
    [[nodiscard]] std::string_view text() const noexcept { return body_; }

    /// The body as raw octets.
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept {
        return {reinterpret_cast<const std::uint8_t*>(body_.data()), body_.size()};
    }

    /// Body size in octets.
    [[nodiscard]] std::size_t size() const noexcept { return body_.size(); }

private:
    int status_{0};
    std::multimap<std::string, std::string> headers_;
    std::multimap<std::string, std::string> trailers_;
    std::string body_;
};

/// Client-level options.
struct Options {
    HttpVersion version{HttpVersion::AUTO};
    bool keep_alive{true};
    std::string user_agent{};
    bool follow_redirects{true};
    int max_redirects{10};
    Limits limits{};
    std::chrono::milliseconds connect_timeout{5000};
    net::ConnectOptions connect{};
    net::TlsOptions tls{};
    std::shared_ptr<const net::TlsContext> tls_context{};
    std::shared_ptr<const H2Runtime> h2_runtime{};
    net::HostResolver resolve{};
    std::optional<domain::AddressFamily> address_family{};
    std::shared_ptr<net::StreamFactory> factory{};
};

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_TYPES_H
