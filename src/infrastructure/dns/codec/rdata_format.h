//
// dns — RDATA wire-to-presentation formatting helpers.
//

#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_RDATA_FORMAT_H
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_RDATA_FORMAT_H

#include <cstdint>
#include <expected>
#include <span>
#include <string>

#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/codec/types.h"

namespace dns {

/// Render a parsed resource record's RDATA into presentation text.
[[nodiscard]] std::expected<std::string, domain::DnsErrorInfo> format_rdata(const ResourceRecord& rr,
                                                                            std::span<const std::uint8_t> wire);

}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_RDATA_FORMAT_H
