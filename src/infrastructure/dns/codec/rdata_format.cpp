//
// dns — RDATA wire-to-presentation formatting helpers implementation.
//

#include "rdata_format.h"

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

#include <magic_enum/magic_enum.hpp>
#include <yaddnsc/util/format.hpp>

#include "domain/error/dns_error.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/codec/wire_name.h"
#include "support/bytes.hpp"
#include "support/fmt.hpp"

namespace dns {
namespace {

using FormatResult = std::expected<std::string, domain::DnsErrorInfo>;

[[nodiscard]] std::unexpected<domain::DnsErrorInfo> parse_error(std::string message) {
    return std::unexpected(domain::DnsErrorInfo{domain::DnsError::PARSE, std::move(message)});
}

[[nodiscard]] FormatResult format_inet(const std::span<const std::uint8_t> rdata, const std::size_t expected_size,
                                       const std::string_view label) {
    if (rdata.size() != expected_size) [[unlikely]] {
        return parse_error(fmt::format("Invalid {} record RDATA length: {}", label, rdata.size()));
    }
    const auto address = domain::InetAddress::from_bytes(rdata);
    if (!address.has_value()) [[unlikely]] {
        return parse_error(fmt::format("Invalid {} record: address conversion failed", label));
    }
    return address->to_string();
}

[[nodiscard]] FormatResult format_txt(const std::span<const std::uint8_t> rdata) {
    const auto rdlen = rdata.size();
    std::string result;
    result.reserve(rdlen);
    std::size_t pos = 0;
    while (pos < rdlen) {
        const auto seg_len = static_cast<std::size_t>(rdata[pos]);
        if (pos + 1 + seg_len > rdlen) {
            return parse_error(
                fmt::format("Invalid TXT record: segment length {} exceeds RDATA at offset {}", seg_len, pos));
        }
        if (!result.empty()) {
            result += ' ';
        }
        result.append(reinterpret_cast<const char*>(rdata.data() + pos + 1), seg_len);
        pos += 1 + seg_len;
    }
    return result;
}

[[nodiscard]] FormatResult format_domain_name(const std::span<const std::uint8_t> wire, const std::size_t rdata_offset,
                                              const std::size_t rdlen) {
    std::size_t name_offset = rdata_offset;
    auto name = decompress_name(wire, name_offset);
    if (!name) {
        return std::unexpected(std::move(name.error()));
    }
    if (name_offset > rdata_offset + rdlen) [[unlikely]] {
        return parse_error("Invalid domain name record: name exceeds RDATA length");
    }
    return name;
}

[[nodiscard]] FormatResult format_mx(const std::span<const std::uint8_t> wire, const std::size_t rdata_offset,
                                     const std::size_t rdlen) {
    if (rdlen < 3) [[unlikely]] {
        return parse_error(fmt::format("Invalid MX record RDATA length: {}", rdlen));
    }
    const auto rdata = wire.subspan(rdata_offset, rdlen);
    const auto pref = support::bytes::read_u16_be(rdata);
    std::size_t name_offset = rdata_offset + 2;
    auto exchange = decompress_name(wire, name_offset);
    if (!exchange) {
        return std::unexpected(std::move(exchange.error()));
    }
    if (name_offset > rdata_offset + rdlen) [[unlikely]] {
        return parse_error("Invalid MX record: name extends past RDATA");
    }
    return fmt::format("{} {}", pref, *exchange);
}

[[nodiscard]] FormatResult format_soa(const std::span<const std::uint8_t> wire, const std::size_t rdata_offset,
                                      const std::size_t rdlen) {
    if (rdlen < 22) [[unlikely]] {
        return parse_error(fmt::format("Invalid SOA record RDATA length: {}", rdlen));
    }
    std::size_t offset = rdata_offset;
    auto mname = decompress_name(wire, offset);
    if (!mname) {
        return std::unexpected(std::move(mname.error()));
    }
    auto rname = decompress_name(wire, offset);
    if (!rname) {
        return std::unexpected(std::move(rname.error()));
    }
    if (offset > rdata_offset + rdlen) [[unlikely]] {
        return parse_error("Invalid SOA record: names extend past RDATA");
    }
    constexpr std::size_t SOA_TIMERS_SIZE = 20;
    if (offset + SOA_TIMERS_SIZE > rdata_offset + rdlen) [[unlikely]] {
        return parse_error("Invalid SOA record: timer fields exceed RDATA length");
    }
    const auto timers = wire.subspan(offset, SOA_TIMERS_SIZE);
    const auto serial = support::bytes::read_u32_be(timers);
    const auto refresh = support::bytes::read_u32_be(timers.subspan(4));
    const auto retry = support::bytes::read_u32_be(timers.subspan(8));
    const auto expire = support::bytes::read_u32_be(timers.subspan(12));
    const auto minimum = support::bytes::read_u32_be(timers.subspan(16));
    return fmt::format("{} {} {} {} {} {} {}", *mname, *rname, serial, refresh, retry, expire, minimum);
}

[[nodiscard]] FormatResult format_srv(const std::span<const std::uint8_t> wire, const std::size_t rdata_offset,
                                      const std::size_t rdlen) {
    if (rdlen < 7) [[unlikely]] {
        return parse_error(fmt::format("Invalid SRV record RDATA length: {}", rdlen));
    }
    const auto rdata = wire.subspan(rdata_offset, rdlen);
    const auto priority = support::bytes::read_u16_be(rdata);
    const auto weight = support::bytes::read_u16_be(rdata.subspan(2));
    const auto port = support::bytes::read_u16_be(rdata.subspan(4));
    std::size_t name_offset = rdata_offset + 6;
    auto target = decompress_name(wire, name_offset);
    if (!target) {
        return std::unexpected(std::move(target.error()));
    }
    if (name_offset > rdata_offset + rdlen) [[unlikely]] {
        return parse_error("Invalid SRV record: target name exceeds RDATA length");
    }
    return fmt::format("{} {} {} {}", priority, weight, port, *target);
}

}  // namespace

std::expected<std::string, domain::DnsErrorInfo> format_rdata(const ResourceRecord& rr,
                                                              const std::span<const std::uint8_t> wire) {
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
            return parse_error(fmt::format("DNS parsing: record type {} with code {} is not supported yet",
                                           type_name.empty() ? "?" : type_name, static_cast<std::uint16_t>(rr.type)));
        }
    }
}

}  // namespace dns
