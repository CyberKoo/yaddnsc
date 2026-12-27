#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_UTIL_HPP
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_UTIL_HPP

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "domain/dns/record_kind.h"
#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/codec/types.h"

/// DNS utility — compile-time type conversion helpers.
namespace dns::Util {
/// Convert RecordKind to the corresponding wire-format RecordType.
///
/// @param kind  The RecordKind from the updater layer.
/// @return      The corresponding RecordType for wire-format construction.
[[nodiscard]] constexpr RecordType type_to_record_type(domain::RecordKind kind) noexcept {
    switch (kind) {
        case domain::RecordKind::A:
            return RecordType::A;
        case domain::RecordKind::AAAA:
            return RecordType::AAAA;
        case domain::RecordKind::TXT:
            return RecordType::TXT;
    }
    // All RecordKind enumerators are handled above.  The trailing
    // std::unreachable() suppresses -Werror=return-type.  If reached
    // (e.g. a new enumerator was added without updating this switch),
    // -Wswitch will fire because there is no default label.
    std::unreachable();
}

/// Classify a server's RCODE consistently at every DNS entry point.
/// NOERROR still requires the caller to check for usable records.
[[nodiscard]] inline std::optional<domain::DnsErrorInfo> rcode_error(Rcode rcode, const std::string_view host) {
    if (rcode == Rcode::NOERROR) {
        return std::nullopt;
    }
    std::string prefix;
    prefix.reserve(18 + host.size());
    prefix.append("DNS lookup for \"");
    prefix.append(host);
    prefix.push_back('"');
    switch (rcode) {
        case Rcode::NOERROR:
            return std::nullopt;
        case Rcode::NXDOMAIN:
            return domain::DnsErrorInfo{domain::DnsError::NX_DOMAIN, std::move(prefix) + " returned NXDOMAIN"};
        case Rcode::SERVFAIL:
            return domain::DnsErrorInfo{domain::DnsError::RETRY, std::move(prefix) + " returned SERVFAIL"};
        case Rcode::REFUSED:
            return domain::DnsErrorInfo{domain::DnsError::SERVER_REFUSED, std::move(prefix) + " was refused"};
        default:
            return domain::DnsErrorInfo{domain::DnsError::UNKNOWN, std::move(prefix) + " returned RCODE " +
                                                                       std::to_string(std::to_underlying(rcode))};
    }
}
}  // namespace dns::Util

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_UTIL_HPP
