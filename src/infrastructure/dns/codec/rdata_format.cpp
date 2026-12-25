//
// dns — RDATA wire-to-presentation formatting helpers implementation.
//

#include "rdata_format.h"

#include <cstddef>
#include <string>
#include <string_view>

#include <magic_enum/magic_enum.hpp>
#include <yaddnsc/util/format.hpp>

#include "domain/error/dns_error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/codec/dns_lookup_exception.h"
#include "infrastructure/dns/codec/wire_name.h"
#include "support/bytes.hpp"
#include "support/fmt.hpp"

namespace dns {
namespace {

[[nodiscard]] std::string format_inet(const std::span<const std::uint8_t> rdata, const std::size_t expected_size,
                                      const std::string_view label) {
    if (rdata.size() != expected_size) [[unlikely]] {
        throw DnsLookupException(fmt::format("Invalid {} record RDATA length: {}", label, rdata.size()),
                                 domain::DnsError::PARSE);
    }
    const auto address = domain::InetAddress::from_bytes(rdata);
    if (!address.has_value()) [[unlikely]] {
        throw DnsLookupException(fmt::format("Invalid {} record: address conversion failed", label),
                                 domain::DnsError::PARSE);
    }
    return address->to_string();
}

[[nodiscard]] std::string format_txt(const std::span<const std::uint8_t> rdata) {
    const auto rdlen = rdata.size();
    std::string result;
    std::size_t pos = 0;
    while (pos < rdlen) {
        const auto seg_len = static_cast<std::size_t>(rdata[pos]);
        if (pos + 1 + seg_len > rdlen) {
            throw DnsLookupException(
                fmt::format("Invalid TXT record: segment length {} exceeds RDATA at offset {}", seg_len, pos),
                domain::DnsError::PARSE);
        }
        if (!result.empty()) {
            result += ' ';
        }
        result.append(reinterpret_cast<const char*>(rdata.data() + pos + 1), seg_len);
        pos += 1 + seg_len;
    }
    return result;
}

[[nodiscard]] std::string format_domain_name(const std::span<const std::uint8_t> wire, const std::size_t rdata_offset,
                                             const std::size_t rdlen) {
    std::size_t name_offset = rdata_offset;
    auto name = decompress_name(wire, name_offset);
    if (name_offset > rdata_offset + rdlen) [[unlikely]] {
        throw DnsLookupException("Invalid domain name record: name exceeds RDATA length", domain::DnsError::PARSE);
    }
    return name;
}

[[nodiscard]] std::string format_mx(const std::span<const std::uint8_t> wire, const std::size_t rdata_offset,
                                    const std::size_t rdlen) {
    if (rdlen < 3) [[unlikely]] {
        throw DnsLookupException(fmt::format("Invalid MX record RDATA length: {}", rdlen), domain::DnsError::PARSE);
    }
    const auto rdata = wire.subspan(rdata_offset, rdlen);
    const auto pref = Utils::Bytes::read_u16_be(rdata);
    std::size_t name_offset = rdata_offset + 2;
    const auto exchange = decompress_name(wire, name_offset);
    if (name_offset > rdata_offset + rdlen) [[unlikely]] {
        throw DnsLookupException("Invalid MX record: name extends past RDATA", domain::DnsError::PARSE);
    }
    return fmt::format("{} {}", pref, exchange);
}

[[nodiscard]] std::string format_soa(const std::span<const std::uint8_t> wire, const std::size_t rdata_offset,
                                     const std::size_t rdlen) {
    if (rdlen < 22) [[unlikely]] {
        throw DnsLookupException(fmt::format("Invalid SOA record RDATA length: {}", rdlen), domain::DnsError::PARSE);
    }
    std::size_t offset = rdata_offset;
    const auto mname = decompress_name(wire, offset);
    const auto rname = decompress_name(wire, offset);
    if (offset > rdata_offset + rdlen) [[unlikely]] {
        throw DnsLookupException("Invalid SOA record: names extend past RDATA", domain::DnsError::PARSE);
    }
    constexpr std::size_t SOA_TIMERS_SIZE = 20;
    if (offset + SOA_TIMERS_SIZE > rdata_offset + rdlen) [[unlikely]] {
        throw DnsLookupException("Invalid SOA record: timer fields exceed RDATA length", domain::DnsError::PARSE);
    }
    const auto timers = wire.subspan(offset, SOA_TIMERS_SIZE);
    const auto serial = Utils::Bytes::read_u32_be(timers);
    const auto refresh = Utils::Bytes::read_u32_be(timers.subspan(4));
    const auto retry = Utils::Bytes::read_u32_be(timers.subspan(8));
    const auto expire = Utils::Bytes::read_u32_be(timers.subspan(12));
    const auto minimum = Utils::Bytes::read_u32_be(timers.subspan(16));
    return fmt::format("{} {} {} {} {} {} {}", mname, rname, serial, refresh, retry, expire, minimum);
}

[[nodiscard]] std::string format_srv(const std::span<const std::uint8_t> wire, const std::size_t rdata_offset,
                                     const std::size_t rdlen) {
    if (rdlen < 7) [[unlikely]] {
        throw DnsLookupException(fmt::format("Invalid SRV record RDATA length: {}", rdlen), domain::DnsError::PARSE);
    }
    const auto rdata = wire.subspan(rdata_offset, rdlen);
    const auto priority = Utils::Bytes::read_u16_be(rdata);
    const auto weight = Utils::Bytes::read_u16_be(rdata.subspan(2));
    const auto port = Utils::Bytes::read_u16_be(rdata.subspan(4));
    std::size_t name_offset = rdata_offset + 6;
    const auto target = decompress_name(wire, name_offset);
    if (name_offset > rdata_offset + rdlen) [[unlikely]] {
        throw DnsLookupException("Invalid SRV record: target name exceeds RDATA length", domain::DnsError::PARSE);
    }
    return fmt::format("{} {} {} {}", priority, weight, port, target);
}

}  // namespace

std::string format_rdata(const ResourceRecord& rr, const std::span<const std::uint8_t> wire) {
    const std::size_t rdlen = rr.rdata_length;
    const auto rdata = wire.subspan(rr.rdata_offset, rdlen);

    switch (rr.type) {
        case static_cast<std::uint16_t>(RecordType::A):
            return format_inet(rdata, domain::Inet4Address::ADDR_LEN, "A");
        case static_cast<std::uint16_t>(RecordType::AAAA):
            return format_inet(rdata, domain::Inet6Address::ADDR_LEN, "AAAA");
        case static_cast<std::uint16_t>(RecordType::TXT):
            return format_txt(rdata);
        case static_cast<std::uint16_t>(RecordType::CNAME):
        case static_cast<std::uint16_t>(RecordType::NS):
        case static_cast<std::uint16_t>(RecordType::PTR):
            return format_domain_name(wire, rr.rdata_offset, rdlen);
        case static_cast<std::uint16_t>(RecordType::MX):
            return format_mx(wire, rr.rdata_offset, rdlen);
        case static_cast<std::uint16_t>(RecordType::SOA):
            return format_soa(wire, rr.rdata_offset, rdlen);
        case static_cast<std::uint16_t>(RecordType::SRV):
            return format_srv(wire, rr.rdata_offset, rdlen);
        default: {
            const auto type_name = magic_enum::enum_name(static_cast<RecordType>(rr.type));
            throw DnsLookupException(
                fmt::format("DNS parsing: record type {} with code {} is not supported yet",
                            type_name.empty() ? "?" : type_name, static_cast<std::uint16_t>(rr.type)),
                domain::DnsError::PARSE);
        }
    }
}

}  // namespace dns
