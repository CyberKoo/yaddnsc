#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_UTIL_HPP
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_UTIL_HPP

#include <optional>
#include <string_view>
#include <utility>

#include "domain/dns/record_kind.h"
#include "domain/error/dns_error.h"
#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/codec/types.h"
#include "support/fmt.hpp"

namespace dns {

/// Convert a domain RecordKind to the corresponding wire-format RecordType.
[[nodiscard]] constexpr RecordType to_record_type(const domain::RecordKind kind) noexcept {
    switch (kind) {
        case domain::RecordKind::A:
            return RecordType::A;
        case domain::RecordKind::AAAA:
            return RecordType::AAAA;
        case domain::RecordKind::TXT:
            return RecordType::TXT;
    }
    std::unreachable();
}

/// Classify a server's RCODE consistently at every DNS entry point.
/// NOERROR returns nullopt; callers still check for usable records.
[[nodiscard]] inline std::optional<domain::DnsErrorInfo> classify_rcode(const Rcode rcode,
                                                                        const std::string_view host) {
    switch (rcode) {
        case Rcode::NOERROR:
            return std::nullopt;
        case Rcode::NXDOMAIN:
            return domain::DnsErrorInfo{domain::DnsError::NX_DOMAIN,
                                        fmt::format(R"(DNS lookup for "{}" returned NXDOMAIN)", host)};
        case Rcode::SERVFAIL:
            return domain::DnsErrorInfo{domain::DnsError::RETRY,
                                        fmt::format(R"(DNS lookup for "{}" returned SERVFAIL)", host)};
        case Rcode::REFUSED:
            return domain::DnsErrorInfo{domain::DnsError::SERVER_REFUSED,
                                        fmt::format(R"(DNS lookup for "{}" was refused)", host)};
        default:
            return domain::DnsErrorInfo{
                domain::DnsError::UNKNOWN,
                fmt::format(R"(DNS lookup for "{}" returned RCODE {})", host, std::to_underlying(rcode))};
    }
}

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_UTIL_HPP
