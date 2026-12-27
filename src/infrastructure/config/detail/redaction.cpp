#include "redaction.h"

#include <algorithm>
#include <cctype>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include <glaze/glaze.hpp>
#include <glaze/json/generic_fwd.hpp>
#include <yaddnsc/util/format.hpp>

#include "domain/config/dns_config.h"
#include "domain/error/error.h"
#include "infrastructure/config/detail/config.h"
#include "infrastructure/config/detail/glaze_meta.hpp"  // IWYU pragma: keep
#include "support/fmt.hpp"
#include "support/redact.hpp"

namespace {
using support::redact_uri_credentials;

[[nodiscard]] bool icontains(const std::string_view haystack, const std::string_view lower_needle) noexcept {
    const auto match = std::ranges::search(haystack, lower_needle, [](const char a, const char b) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(a))) == b;
    });
    return !match.empty();
}

/// Key-name matching is a substring rule on purpose: driver parameter names are
/// provider-defined, so the set of secret-bearing keys is not enumerable here.
[[nodiscard]] bool is_sensitive_key(const std::string_view key) noexcept {
    return icontains(key, "token") || icontains(key, "password") || icontains(key, "secret") || icontains(key, "key");
}

void redact_sensitive_fields(glz::generic& value) {
    if (value.is_object()) {
        for (auto& entry : value.get_object()) {
            if (is_sensitive_key(entry.first)) {
                entry.second = "***";
            } else {
                redact_sensitive_fields(entry.second);
            }
        }
    } else if (value.is_array()) {
        for (auto& element : value.get_array()) {
            redact_sensitive_fields(element);
        }
    }
}
}  // namespace

std::expected<std::string, domain::ConfigError> config::redacted_json(AppConfig config) {
    for (auto& server : config.resolver.servers) {
        redact_uri_credentials(server.address);
    }
    for (auto& domain_config : config.domains) {
        for (auto& subdomain : domain_config.subdomains) {
            redact_uri_credentials(subdomain.ip_source_param);
            redact_sensitive_fields(subdomain.driver_params);
        }
    }

    std::string json;
    if (const auto ec = glz::write_json(config, json)) {
        return std::unexpected(
            domain::ConfigError{domain::ConfigError::Code::SERIALIZE_FAILED,
                                fmt::format("Failed to serialize config: {}", glz::format_error(ec))});
    }
    return json;
}
