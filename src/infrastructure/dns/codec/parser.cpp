// Self-contained DNS wire-format parser implementation.
// See parser.h for details.
//
#include "parser.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <string>
#include <utility>
#include <vector>

#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>
#include <yaddnsc/util/format.hpp>

#include "domain/error/dns_error.h"
#include "infrastructure/dns/codec/rdata_format.h"
#include "infrastructure/dns/codec/validator.h"
#include "infrastructure/dns/codec/wire_name.h"
#include "support/bytes.hpp"
#include "support/fmt.hpp"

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
}  // namespace

dns::RecordParser::RecordParser(const std::span<const std::uint8_t> data, ParsedMessage message) noexcept
    : wire_(data), message_(std::move(message)) {}

std::expected<dns::RecordParser, domain::DnsErrorInfo> dns::RecordParser::create(
    const std::span<const std::uint8_t> data) {
    auto message = parse_message(data);
    if (!message) {
        return std::unexpected(std::move(message.error()));
    }
    SPDLOG_TRACE(R"(DNS message parser initialised (message size: {}, answer count: {}))", data.size(),
                 message->ancount);
    return RecordParser{data, std::move(*message)};
}

std::expected<dns::EdnsInfo, domain::DnsErrorInfo> dns::RecordParser::parse_edns(
    const ResourceRecord& rr, const std::span<const std::uint8_t> wire) {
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
        opt.code = support::bytes::read_u16_be(rdata.subspan(pos));
        const auto opt_len = static_cast<size_t>(support::bytes::read_u16_be(rdata.subspan(pos + 2)));
        pos += 4;
        if (pos + opt_len > rdata.size()) [[unlikely]] {
            return parse_error(
                fmt::format("EDNS0 option {} data truncated at offset {} (declared {})", opt.code, pos, opt_len));
        }
        opt.data.assign(rdata.begin() + static_cast<std::ptrdiff_t>(pos),
                        rdata.begin() + static_cast<std::ptrdiff_t>(pos + opt_len));
        pos += opt_len;
        info.options.push_back(std::move(opt));
    }

    return info;
}

std::expected<dns::ResourceRecord, domain::DnsErrorInfo> dns::RecordParser::parse_rr(
    const std::span<const std::uint8_t> data, size_t& offset, const bool copy_rdata) {
    ResourceRecord rr{};
    auto name = decompress_name(data, offset);
    if (!name) {
        return std::unexpected(std::move(name.error()));
    }
    rr.name = std::move(*name);
    if (offset + RR_FIXED_SIZE > data.size()) [[unlikely]] {
        return parse_error(fmt::format("DNS RR header truncated at offset {}", offset));
    }
    rr.type = support::bytes::read_u16_be(data.subspan(offset));
    rr.qclass = support::bytes::read_u16_be(data.subspan(offset + 2));
    rr.ttl = support::bytes::read_u32_be(data.subspan(offset + 4));
    const auto rd_length = static_cast<size_t>(support::bytes::read_u16_be(data.subspan(offset + 8)));
    offset += RR_FIXED_SIZE;
    if (offset + rd_length > data.size()) [[unlikely]] {
        return parse_error(fmt::format("DNS RDATA truncated at offset {} (declared {})", offset, rd_length));
    }
    rr.rdata_offset = offset;
    rr.rdata_length = rd_length;
    if (copy_rdata) [[likely]] {
        rr.rdata.assign(data.begin() + static_cast<std::ptrdiff_t>(offset),
                        data.begin() + static_cast<std::ptrdiff_t>(offset + rd_length));
    }
    offset += rd_length;
    return rr;
}

std::expected<dns::ParsedMessage, domain::DnsErrorInfo> dns::RecordParser::parse_message(
    const std::span<const std::uint8_t> data, const bool copy_rdata) {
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

    m.qdcount = support::bytes::read_u16_be(data.subspan(4));
    m.ancount = support::bytes::read_u16_be(data.subspan(6));
    m.nscount = support::bytes::read_u16_be(data.subspan(8));
    m.arcount = support::bytes::read_u16_be(data.subspan(10));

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
        q.qtype = support::bytes::read_u16_be(data.subspan(offset));
        q.qclass = support::bytes::read_u16_be(data.subspan(offset + 2));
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
        if (rr->type == static_cast<std::uint16_t>(RecordType::OPT)) [[unlikely]] {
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
        m.rcode = static_cast<Rcode>(static_cast<std::uint16_t>(m.rcode) | (m.edns->extended_rcode << 4));
    }

    return m;
}

std::expected<dns::Question, domain::DnsErrorInfo> dns::RecordParser::parse_question(
    const std::span<const std::uint8_t> data) {
    return decode_first_question(data);
}

size_t dns::RecordParser::record_count() const noexcept {
    return static_cast<size_t>(message_.ancount);
}

std::expected<std::string, domain::DnsErrorInfo> dns::RecordParser::parse_record(size_t index) const {
    const auto& msg = message_;
    if (index >= static_cast<size_t>(msg.ancount)) {
        return parse_error(
            fmt::format("DNS parse_record: index {} out of bounds (answer count: {})", index, msg.ancount));
    }

    const auto& rr = msg.answers[index];
    [[maybe_unused]] const auto type_name = magic_enum::enum_name(static_cast<RecordType>(rr.type));
    SPDLOG_TRACE(R"(Parsing DNS record #{}: type={} with code {}, name="{}")", index,
                 type_name.empty() ? "?" : type_name, rr.type, rr.name);

    return format_rdata(rr, wire_);
}

std::expected<dns::ParsedResponse, domain::DnsErrorInfo> dns::RecordParser::parse_response(
    const std::span<const std::uint8_t> data, const std::string_view host,
    const std::optional<RecordType> type_filter) {
    auto message = parse_message(data);
    if (!message) {
        return std::unexpected(std::move(message.error()));
    }
    ParsedResponse response;
    response.rcode = message->rcode;

    if (response.rcode == Rcode::NOERROR) {
        if (auto selected = Validator::select_answers(*message, data, host, type_filter); !selected) {
            return std::unexpected(std::move(selected.error()));
        }
        if (type_filter) {
            std::erase_if(message->answers, [type_filter](const auto& rr) {
                return rr.type != static_cast<std::uint16_t>(*type_filter);
            });
        }
        response.answers = std::move(message->answers);
    }

    return response;
}

std::expected<dns::FormattedResponse, domain::DnsErrorInfo> dns::RecordParser::parse_strings(
    const std::span<const std::uint8_t> data, const std::string_view host,
    const std::optional<RecordType> type_filter) {
    auto msg = parse_message(data, false);
    if (!msg) {
        return std::unexpected(std::move(msg.error()));
    }
    FormattedResponse response;
    response.rcode = msg->rcode;

    if (response.rcode == Rcode::NOERROR) [[likely]] {
        if (auto selected = Validator::select_answers(*msg, data, host, type_filter); !selected) {
            return std::unexpected(std::move(selected.error()));
        }
        response.records.reserve(msg->answers.size());
        for (const auto& answer : msg->answers) {
            if (type_filter.has_value() && answer.type != static_cast<std::uint16_t>(*type_filter)) {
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
