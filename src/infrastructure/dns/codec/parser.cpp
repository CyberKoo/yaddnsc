// Self-contained stateless DNS wire-format parser implementation.
// See parser.h for details.
//
#include "parser.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <string>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>
#include <yaddnsc/util/format.hpp>

#include "domain/error/dns_error.h"
#include "infrastructure/dns/codec/rdata_format.h"
#include "infrastructure/dns/codec/util.hpp"
#include "infrastructure/dns/codec/validator.h"
#include "infrastructure/dns/codec/wire_name.h"
#include "support/bytes.hpp"
#include "support/fmt.hpp"

namespace dns {
namespace {
constexpr size_t QUESTION_FIXED_SIZE = 4;  // QTYPE(2) + QCLASS(2)
constexpr size_t RR_FIXED_SIZE = 10;       // TYPE(2) + CLASS(2) + TTL(4) + RDLENGTH(2)

constexpr uint8_t FLAGS_QR = 0x80;      // byte 2
constexpr uint8_t FLAGS_AA = 0x04;      // byte 2
constexpr uint8_t FLAGS_TC = 0x02;      // byte 2
constexpr uint8_t FLAGS_RD = 0x01;      // byte 2
constexpr uint8_t FLAGS3_RA = 0x80;     // byte 3
constexpr uint8_t FLAGS3_RCODE = 0x0F;  // byte 3, lower 4 bits

constexpr uint32_t EDNS_TTL_RCODE_MASK = 0xFF000000U;
constexpr uint32_t EDNS_TTL_VERSION_MASK = 0x00FF0000U;
constexpr uint32_t EDNS_TTL_DO_MASK = 0x00008000U;
constexpr uint16_t EDNS_MIN_UDP_PAYLOAD = 512;  // RFC 6891 §6.2.3

[[nodiscard]] std::unexpected<domain::DnsErrorInfo> parse_error(std::string message) {
    return std::unexpected(domain::DnsErrorInfo{domain::DnsError::PARSE, std::move(message)});
}

[[nodiscard]] std::expected<EdnsInfo, domain::DnsErrorInfo> parse_edns(const ResourceRecord& rr,
                                                                       const std::span<const std::uint8_t> wire) {
    EdnsInfo info{};
    info.udp_payload_size = std::max(rr.qclass, EDNS_MIN_UDP_PAYLOAD);
    info.extended_rcode = static_cast<uint8_t>((rr.ttl & EDNS_TTL_RCODE_MASK) >> 24);
    info.version = static_cast<uint8_t>((rr.ttl & EDNS_TTL_VERSION_MASK) >> 16);
    info.dnssec_ok = (rr.ttl & EDNS_TTL_DO_MASK) != 0;

    const auto rdata = wire.subspan(rr.rdata_offset, rr.rdata_length);
    size_t pos = 0;
    while (pos < rdata.size()) {
        if (pos + 4 > rdata.size()) [[unlikely]] {
            return parse_error(fmt::format("EDNS0 option header truncated at RDATA offset {}", pos));
        }
        EdnsOption opt{};
        opt.code = support::bytes::read_u16_be(rdata, pos);
        const auto opt_len = static_cast<size_t>(support::bytes::read_u16_be(rdata, pos + 2));
        pos += 4;
        if (pos + opt_len > rdata.size()) [[unlikely]] {
            return parse_error(
                fmt::format("EDNS0 option {} data truncated at offset {} (declared {})", opt.code, pos, opt_len));
        }
        const auto opt_slice = rdata.subspan(pos, opt_len);
        opt.data.assign(opt_slice.begin(), opt_slice.end());
        pos += opt_len;
        info.options.push_back(std::move(opt));
    }

    return info;
}

[[nodiscard]] std::expected<ResourceRecord, domain::DnsErrorInfo> parse_rr(const std::span<const std::uint8_t> data,
                                                                           size_t& offset, const bool copy_rdata) {
    ResourceRecord rr{};
    auto name = decompress_name(data, offset);
    if (!name) {
        return std::unexpected(std::move(name.error()));
    }
    rr.name = std::move(*name);
    if (offset + RR_FIXED_SIZE > data.size()) [[unlikely]] {
        return parse_error(fmt::format("DNS RR header truncated at offset {}", offset));
    }
    rr.type = support::bytes::read_u16_be(data, offset);
    rr.qclass = support::bytes::read_u16_be(data, offset + 2);
    rr.ttl = support::bytes::read_u32_be(data, offset + 4);
    const auto rd_length = static_cast<size_t>(support::bytes::read_u16_be(data, offset + 8));
    offset += RR_FIXED_SIZE;
    if (offset + rd_length > data.size()) [[unlikely]] {
        return parse_error(fmt::format("DNS RDATA truncated at offset {} (declared {})", offset, rd_length));
    }
    rr.rdata_offset = offset;
    rr.rdata_length = rd_length;
    if (copy_rdata) [[likely]] {
        const auto rd_slice = data.subspan(offset, rd_length);
        rr.rdata.assign(rd_slice.begin(), rd_slice.end());
    }
    offset += rd_length;
    return rr;
}
}  // namespace

std::expected<Question, domain::DnsErrorInfo> parse_question(const std::span<const std::uint8_t> data) {
    return decode_first_question(data);
}

std::expected<ParsedMessage, domain::DnsErrorInfo> parse_message(const std::span<const std::uint8_t> data,
                                                                 const bool copy_rdata) {
    if (data.size() < HEADER_SIZE) [[unlikely]] {
        return parse_error(fmt::format("DNS packet too short: {} bytes (minimum {} bytes)", data.size(), HEADER_SIZE));
    }

    ParsedMessage m{};
    m.id = support::bytes::read_u16_be(data);
    const auto flags2 = data[2];
    const auto flags3 = data[3];
    m.qr = (flags2 & FLAGS_QR) != 0;
    m.opcode = static_cast<uint8_t>((data[2] >> 3) & 0x0F);
    m.aa = (flags2 & FLAGS_AA) != 0;
    m.tc = (flags2 & FLAGS_TC) != 0;
    m.rd = (flags2 & FLAGS_RD) != 0;
    m.ra = (flags3 & FLAGS3_RA) != 0;
    m.rcode = static_cast<Rcode>(flags3 & FLAGS3_RCODE);

    m.qdcount = support::bytes::read_u16_be(data, 4);
    m.ancount = support::bytes::read_u16_be(data, 6);
    m.nscount = support::bytes::read_u16_be(data, 8);
    m.arcount = support::bytes::read_u16_be(data, 10);

    const auto minimum_size = HEADER_SIZE + size_t{m.qdcount} * QUESTION_FIXED_SIZE + size_t{m.qdcount} +
                              (size_t{m.ancount} + m.nscount + m.arcount) * (RR_FIXED_SIZE + 1);
    if (minimum_size > data.size()) {
        return parse_error("DNS section counts exceed the available packet bytes");
    }
    size_t offset = HEADER_SIZE;

    m.questions.reserve(m.qdcount);
    for (uint16_t i = 0; i < m.qdcount; ++i) {
        auto qname = decompress_name(data, offset);
        if (!qname) {
            return std::unexpected(std::move(qname.error()));
        }
        if (offset + QUESTION_FIXED_SIZE > data.size()) [[unlikely]] {
            return parse_error(fmt::format("DNS question section truncated at offset {}", offset));
        }
        Question q{};
        q.qname = std::move(*qname);
        q.qtype = support::bytes::read_u16_be(data, offset);
        q.qclass = support::bytes::read_u16_be(data, offset + 2);
        offset += QUESTION_FIXED_SIZE;
        m.questions.push_back(std::move(q));
    }

    m.answers.reserve(m.ancount);
    for (uint16_t i = 0; i < m.ancount; ++i) {
        auto rr = parse_rr(data, offset, copy_rdata);
        if (!rr) {
            return std::unexpected(std::move(rr.error()));
        }
        m.answers.push_back(std::move(*rr));
    }

    m.authorities.reserve(m.nscount);
    for (uint16_t i = 0; i < m.nscount; ++i) {
        auto rr = parse_rr(data, offset, copy_rdata);
        if (!rr) {
            return std::unexpected(std::move(rr.error()));
        }
        m.authorities.push_back(std::move(*rr));
    }

    m.additionals.reserve(m.arcount);
    for (uint16_t i = 0; i < m.arcount; ++i) {
        auto rr = parse_rr(data, offset, copy_rdata);
        if (!rr) {
            return std::unexpected(std::move(rr.error()));
        }
        if (rr->type == std::to_underlying(RecordType::OPT)) [[unlikely]] {
            if (!rr->name.empty()) {
                return parse_error("Invalid OPT owner name");
            }
            if (m.edns) {
                return parse_error("DNS response has duplicate OPT records");
            }
            auto edns = parse_edns(*rr, data);
            if (!edns) {
                return std::unexpected(std::move(edns.error()));
            }
            m.edns = std::move(*edns);
        }
        m.additionals.push_back(std::move(*rr));
    }

    if (m.edns.has_value()) [[unlikely]] {
        m.rcode = static_cast<Rcode>(std::to_underlying(m.rcode) | (m.edns->extended_rcode << 4));
    }

    return m;
}

std::expected<ParsedResponse, domain::DnsErrorInfo> parse_response(const std::span<const std::uint8_t> data,
                                                                   const std::string_view host,
                                                                   const std::optional<RecordType> type_filter) {
    auto message = parse_message(data);
    if (!message) {
        return std::unexpected(std::move(message.error()));
    }
    ParsedResponse response;
    response.rcode = message->rcode;

    if (response.rcode == Rcode::NOERROR) {
        if (auto selected = validator::select_answers(*message, data, host, type_filter); !selected) {
            return std::unexpected(std::move(selected.error()));
        }
        if (type_filter) {
            std::erase_if(message->answers,
                          [type_filter](const auto& rr) { return rr.type != std::to_underlying(*type_filter); });
        }
        response.answers = std::move(message->answers);
    }

    return response;
}

std::expected<FormattedResponse, domain::DnsErrorInfo> parse_strings(const std::span<const std::uint8_t> data,
                                                                     const std::string_view host,
                                                                     const std::optional<RecordType> type_filter) {
    auto msg = parse_message(data, false);
    if (!msg) {
        return std::unexpected(std::move(msg.error()));
    }
    FormattedResponse response;
    response.rcode = msg->rcode;

    if (response.rcode == Rcode::NOERROR) [[likely]] {
        if (auto selected = validator::select_answers(*msg, data, host, type_filter); !selected) {
            return std::unexpected(std::move(selected.error()));
        }
        response.records.reserve(msg->answers.size());
        for (const auto& answer : msg->answers) {
            if (type_filter.has_value() && answer.type != std::to_underlying(*type_filter)) {
                continue;
            }
            auto record = format_rdata(answer, data);
            if (!record) {
                return std::unexpected(std::move(record.error()));
            }
            SPDLOG_TRACE(R"(DNS answer #{} for "{}": {})", response.records.size(), host, *record);
            response.records.push_back(std::move(*record));
        }
    }

    return response;
}

std::expected<std::vector<std::string>, domain::DnsErrorInfo> extract_formatted_answers(
    const std::span<const std::uint8_t> response, const std::string_view host, const domain::RecordKind kind) {
    auto parsed = parse_strings(response, host, to_record_type(kind));
    if (!parsed) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (auto error = classify_rcode(parsed->rcode, host)) {
        return std::unexpected(std::move(*error));
    }
    if (parsed->records.empty()) {
        return std::unexpected(domain::DnsErrorInfo{
            domain::DnsError::NODATA, fmt::format(R"(DNS lookup for "{}" returned no usable records)", host)});
    }
    return std::move(parsed->records);
}

std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo> extract_address_answers(
    const std::span<const std::uint8_t> response, const std::string_view host, const domain::RecordKind kind) {
    const auto record_type = to_record_type(kind);
    const auto expected_type = std::to_underlying(record_type);
    auto parsed = parse_response(response, host, record_type);
    if (!parsed) {
        return std::unexpected(std::move(parsed.error()));
    }
    if (auto error = classify_rcode(parsed->rcode, host)) {
        return std::unexpected(std::move(*error));
    }
    std::vector<domain::InetAddress> addresses;
    addresses.reserve(parsed->answers.size());
    const std::size_t expected_length =
        kind == domain::RecordKind::A ? domain::Inet4Address::ADDR_LEN : domain::Inet6Address::ADDR_LEN;
    for (const auto& record : parsed->answers) {
        if (record.type != expected_type) {
            continue;
        }
        if (record.rdata.size() != expected_length) {
            return std::unexpected(
                domain::DnsErrorInfo{domain::DnsError::PARSE, "DNS address RDATA length does not match its type"});
        }
        if (auto address = domain::InetAddress::from_bytes(record.rdata)) {
            addresses.push_back(*address);
        }
    }
    if (addresses.empty()) {
        return std::unexpected(domain::DnsErrorInfo{
            domain::DnsError::NODATA, fmt::format(R"(DNS lookup for "{}" returned no usable records)", host)});
    }
    return addresses;
}

}  // namespace dns
