#include "mdns_response.h"

#include <cstddef>
#include <optional>
#include <string>

#include "domain/dns/record_kind.h"
#include "domain/error/dns_error.h"
#include "infrastructure/dns/codec/dns_lookup_exception.h"
#include "infrastructure/dns/codec/parser.h"
#include "infrastructure/dns/codec/types.h"
#include "infrastructure/dns/codec/wire_name.h"

std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo> ipsource::parse_response(
    const std::span<const std::uint8_t> packet, const std::string_view hostname, const domain::RecordKind type) {
    std::uint16_t expected_type = 0;
    std::size_t expected_len = 0;
    switch (type) {
        case domain::RecordKind::A:
            expected_type = static_cast<std::uint16_t>(dns::RecordType::A);
            expected_len = domain::Inet4Address::ADDR_LEN;
            break;
        case domain::RecordKind::AAAA:
            expected_type = static_cast<std::uint16_t>(dns::RecordType::AAAA);
            expected_len = domain::Inet6Address::ADDR_LEN;
            break;
        default:
            return std::unexpected(
                domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, "mDNS only supports A and AAAA record kinds"});
    }

    try {
        const auto msg = dns::RecordParser::parse_message(packet, /*copy_rdata=*/true);
        std::vector<domain::InetAddress> results;
        if (!msg.qr || !msg.aa || msg.opcode != 0 || msg.rcode != dns::Rcode::NOERROR || msg.tc) {
            return results;
        }
        results.reserve(msg.answers.size());

        for (const auto& rr : msg.answers) {
            // The high CLASS bit is the mDNS cache-flush flag, not part of the class.
            if (rr.ttl == 0 || (rr.qclass & 0x7fff) != static_cast<std::uint16_t>(dns::RecordClass::IN) ||
                rr.type != expected_type || !dns::name_matches(rr.name, hostname)) {
                continue;
            }
            if (rr.rdata.size() != expected_len) {
                return std::unexpected(
                    domain::DnsErrorInfo{domain::DnsError::PARSE, "Invalid mDNS address RDATA length"});
            }
            if (const auto address = domain::InetAddress::from_bytes(rr.rdata)) {
                results.push_back(*address);
            }
        }
        return results;
    } catch (const DnsLookupException& error) {
        return std::unexpected(domain::DnsErrorInfo{error.get_error(), error.what()});
    }
}
