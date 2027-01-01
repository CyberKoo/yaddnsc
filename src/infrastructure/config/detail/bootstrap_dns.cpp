#include "bootstrap_dns.h"

#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "domain/network/inet_address.h"
#include "support/uri/uri.h"

namespace config {
namespace {

/// Bare IP address of a URI authority (handles both bare IPv4/IPv6 and
/// RFC 3986 bracketed IPv6 literals, since Uri::get_host() strips brackets).
[[nodiscard]] std::optional<std::string_view> bare_ip_host(const support::Uri& uri) {
    const std::string_view host = uri.get_host();
    if (host.empty() || !domain::InetAddress::parse(host)) {
        return std::nullopt;
    }
    return host;
}

}  // namespace

BootstrapDns resolve_bootstrap_dns(std::string_view field) {
    if (field.empty()) {
        return {.address = {}, .valid = true};
    }

    const auto uri = support::Uri::parse(field);
    if (!uri) {
        return {.address = std::string{field}, .valid = false};
    }

    const auto host = bare_ip_host(*uri);
    if (!host) {
        return {.address = std::string{field}, .valid = false};
    }

    return {.address = std::string{*host},
            .valid = uri->get_schema().empty() && uri->get_port() == 0 && uri->get_path().empty() &&
                     uri->get_query_string().empty()};
}

}  // namespace config
