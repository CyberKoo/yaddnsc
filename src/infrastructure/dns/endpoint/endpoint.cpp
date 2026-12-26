#include "endpoint.h"

#include <string_view>
#include <utility>

#include <yaddnsc/util/format.hpp>

#include "domain/config/dns_config.h"
#include "support/fmt.hpp"

#include "config_cmake.h"

namespace dns {
namespace {

void validate_authority(const std::string_view address, const support::Uri& uri, const std::string_view authority_label,
                        const std::string_view path_label, const bool allow_path, std::vector<std::string>& errors) {
    if (uri.get_host().empty()) {
        errors.push_back(fmt::format(R"({} resolver address "{}" has an empty host)", authority_label, address));
    }
    if (!allow_path) {
        const auto scheme_end = address.find("://");
        const auto authority_start = scheme_end == std::string_view::npos ? 0 : scheme_end + 3;
        if (address.find_first_of("/?#", authority_start) != std::string_view::npos) {
            errors.push_back(fmt::format("{} endpoint must not contain a path, query or fragment", path_label));
        }
    }
    if (uri.get_port() == 0) {
        errors.push_back(fmt::format(R"({} resolver address "{}" has port 0)", authority_label, address));
    }
}

}  // namespace

std::expected<ResolverEndpoint, std::vector<std::string>> parse_resolver_endpoint(const domain::DnsServer& server) {
    const auto& address = server.address;
    auto uri = support::Uri::parse(address);
    std::vector<std::string> errors;
    if (!uri) {
        errors.push_back(fmt::format(R"(Malformed resolver address "{}": {})", address, error_message(uri.error())));
        return std::unexpected(std::move(errors));
    }
    const auto scheme = uri->get_schema();
    if (scheme == "https" || scheme == "tls") {
        const bool is_tls = scheme == "tls";
        validate_authority(address, *uri, "DoH/DoT", "DoT", /*allow_path=*/!is_tls, errors);
        if (!errors.empty()) {
            return std::unexpected(std::move(errors));
        }
        const auto kind = is_tls ? ResolverEndpoint::Kind::DOT : ResolverEndpoint::Kind::DOH;
        const auto port = static_cast<std::uint16_t>(uri->get_port());
        return ResolverEndpoint{kind, std::move(*uri), port, std::nullopt};
    }
    if (scheme == "quic") {
#if !YADDNSC_HAS_DOQ
        errors.push_back(fmt::format(
            R"(DoQ resolver address "{}" is not supported by this build (requires OpenSSL >= 3.2 with QUIC))",
            address));
        return std::unexpected(std::move(errors));
#else
        validate_authority(address, *uri, "DoQ", "DoQ", /*allow_path=*/false, errors);
        if (uri->get_port() == 53) {
            errors.push_back(fmt::format(R"(DoQ resolver address "{}" must not use UDP port 53)", address));
        }
        if (!errors.empty()) {
            return std::unexpected(std::move(errors));
        }
        const auto port = static_cast<std::uint16_t>(uri->get_port());
        return ResolverEndpoint{ResolverEndpoint::Kind::DOQ, std::move(*uri), port, std::nullopt};
#endif
    }
    if (!scheme.empty()) {
        errors.push_back(fmt::format(R"(Resolver address "{}" has unsupported scheme "{}"; )"
#if YADDNSC_HAS_DOQ
                                     R"(use "https", "tls", "quic" or a bare IP literal)",
#else
                                     R"(use "https", "tls" or a bare IP literal)",
#endif
                                     address, scheme));
    } else if (!uri->get_path().empty() || uri->has_query() || address.find('#') != std::string::npos) {
        errors.push_back(fmt::format(R"(Resolver address "{}" carries a path or query; a classic resolver )"
                                     R"(dials host:port only)",
                                     address));
    } else if (auto literal = domain::InetAddress::parse(uri->get_host()); !literal) {
        errors.push_back(fmt::format("Invalid resolver address {}", address));
    } else if (uri->get_port() != 0) {
        errors.push_back(
            fmt::format(R"(Resolver address "{}" carries a port; set "port" on the server entry instead)", address));
    } else if (server.port == 0) {
        errors.emplace_back("Classic DNS port must not be zero");
    } else {
        return ResolverEndpoint{ResolverEndpoint::Kind::CLASSIC, std::move(*uri), server.port, literal};
    }
    return std::unexpected(std::move(errors));
}

}  // namespace dns
