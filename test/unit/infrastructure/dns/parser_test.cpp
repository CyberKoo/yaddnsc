//
// Unit tests for the RecordParser API (dns/parser.h).
//
// Constructs valid DNS wire-format response packets byte-by-byte and verifies
// that RecordParser correctly extracts A, AAAA, TXT, CNAME, NS record types.
// =============================================================================

#include "infrastructure/dns/codec/parser.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "infrastructure/dns/codec/dns_lookup_exception.h"
#include "infrastructure/dns/codec/types.h"

// ===========================================================================
// Helpers for constructing DNS response packets
// ===========================================================================

namespace {
/// Write a 16-bit big-endian value into a buffer at the given offset.
void write_u16_be(std::vector<std::uint8_t>& buf, size_t offset, std::uint16_t v) {
    buf[offset] = static_cast<std::uint8_t>(v >> 8);
    buf[offset + 1] = static_cast<std::uint8_t>(v & 0xFF);
}

/// Encode a domain name (e.g. "example.com") into DNS label format
/// and append to the buffer. Returns the number of bytes written.
size_t encode_name(std::vector<std::uint8_t>& buf, std::string_view name) {
    size_t written = 0;
    size_t pos = 0;
    while (pos < name.size()) {
        auto dot = name.find('.', pos);
        if (dot == std::string::npos)
            dot = name.size();
        auto label_len = static_cast<std::uint8_t>(dot - pos);
        buf.push_back(label_len);
        ++written;
        for (size_t i = 0; i < label_len; ++i) {
            buf.push_back(static_cast<std::uint8_t>(name[pos + i]));
            ++written;
        }
        pos = dot + 1;
    }
    buf.push_back(0);  // root label
    ++written;
    return written;
}

/// Build a minimal DNS response with a single A record.
std::vector<std::uint8_t> make_a_response(std::uint16_t txid, std::array<std::uint8_t, 4> answer_ip,
                                          std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);

    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));
    buf.push_back(0x00);
    buf.push_back(0x04);
    buf.push_back(answer_ip[0]);
    buf.push_back(answer_ip[1]);
    buf.push_back(answer_ip[2]);
    buf.push_back(answer_ip[3]);
    return buf;
}

/// Build a minimal DNS response with a single AAAA record.
std::vector<std::uint8_t> make_aaaa_response(std::uint16_t txid, std::array<std::uint8_t, 16> answer_ip,
                                             std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);

    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x1C);
    buf.push_back(0x00);
    buf.push_back(0x01);

    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x1C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));
    buf.push_back(0x00);
    buf.push_back(0x10);
    for (auto byte : answer_ip) {
        buf.push_back(byte);
    }
    return buf;
}

/// Build a DNS response with a single TXT record.
std::vector<std::uint8_t> make_txt_response(std::uint16_t txid, std::string_view txt_value, std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);

    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x10);
    buf.push_back(0x00);
    buf.push_back(0x01);

    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x10);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));

    auto txt_len = static_cast<std::uint8_t>(txt_value.size());
    auto rdlength = static_cast<std::uint16_t>(1 + txt_len);
    buf.push_back(static_cast<std::uint8_t>(rdlength >> 8));
    buf.push_back(static_cast<std::uint8_t>(rdlength & 0xFF));
    buf.push_back(txt_len);
    for (auto ch : txt_value) {
        buf.push_back(static_cast<std::uint8_t>(ch));
    }
    return buf;
}

/// Build a DNS response with a CNAME record.
std::vector<std::uint8_t> make_cname_response(std::uint16_t txid, std::string_view cname_target) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);

    encode_name(buf, "www.example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x05);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);

    size_t rdlength_offset = buf.size();
    buf.push_back(0x00);
    buf.push_back(0x00);
    size_t rdata_start = buf.size();
    encode_name(buf, cname_target);
    uint16_t rdlength = static_cast<uint16_t>(buf.size() - rdata_start);
    buf[rdlength_offset] = static_cast<uint8_t>(rdlength >> 8);
    buf[rdlength_offset + 1] = static_cast<uint8_t>(rdlength & 0xFF);
    return buf;
}

/// Build a DNS response with a CNAME record followed by an A record for the
/// target — the typical answer to an A query on a CNAME'd name (RFC 1034
/// §3.6.2). The A record's NAME is a compression pointer to the CNAME's RDATA.
std::vector<std::uint8_t> make_cname_chain_response(std::uint16_t txid, std::string_view cname_target,
                                                    std::array<std::uint8_t, 4> target_ip, std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);  // QDCOUNT
    write_u16_be(buf, 6, 2);  // ANCOUNT

    // Question: www.example.com A IN
    encode_name(buf, "www.example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    // Answer 1: CNAME www.example.com → cname_target
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x05);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));

    const size_t rdlength_offset = buf.size();
    buf.push_back(0x00);
    buf.push_back(0x00);
    const size_t rdata_start = buf.size();  // the A record's NAME points here
    encode_name(buf, cname_target);
    const auto rdlength = static_cast<uint16_t>(buf.size() - rdata_start);
    buf[rdlength_offset] = static_cast<uint8_t>(rdlength >> 8);
    buf[rdlength_offset + 1] = static_cast<uint8_t>(rdlength & 0xFF);

    // Answer 2: A cname_target → target_ip
    buf.push_back(static_cast<std::uint8_t>(0xC0 | (rdata_start >> 8)));
    buf.push_back(static_cast<std::uint8_t>(rdata_start & 0xFF));
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));
    buf.push_back(0x00);
    buf.push_back(0x04);
    for (auto byte : target_ip) {
        buf.push_back(byte);
    }
    return buf;
}

/// Build a DNS response with an NS record (type 2).
std::vector<std::uint8_t> make_ns_response(std::uint16_t txid, std::string_view ns_target, std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);

    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x02);
    buf.push_back(0x00);
    buf.push_back(0x01);

    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x02);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));

    size_t rdlength_offset = buf.size();
    buf.push_back(0x00);
    buf.push_back(0x00);
    size_t rdata_start = buf.size();
    encode_name(buf, ns_target);
    uint16_t rdlength = static_cast<uint16_t>(buf.size() - rdata_start);
    buf[rdlength_offset] = static_cast<uint8_t>(rdlength >> 8);
    buf[rdlength_offset + 1] = static_cast<uint8_t>(rdlength & 0xFF);
    return buf;
}

void write_u32_be_bytes(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v >> 24));
    buf.push_back(static_cast<std::uint8_t>(v >> 16));
    buf.push_back(static_cast<std::uint8_t>(v >> 8));
    buf.push_back(static_cast<std::uint8_t>(v & 0xFF));
}

std::vector<std::uint8_t> make_ptr_response(std::uint16_t txid, std::string_view ptr_target, std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));
    size_t rdlength_offset = buf.size();
    buf.push_back(0x00);
    buf.push_back(0x00);
    size_t rdata_start = buf.size();
    encode_name(buf, ptr_target);
    uint16_t rdlength = static_cast<uint16_t>(buf.size() - rdata_start);
    buf[rdlength_offset] = static_cast<uint8_t>(rdlength >> 8);
    buf[rdlength_offset + 1] = static_cast<uint8_t>(rdlength & 0xFF);
    return buf;
}

std::vector<std::uint8_t> make_mx_response(std::uint16_t txid, std::uint16_t preference, std::string_view mx_target,
                                           std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x0F);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x0F);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));
    size_t rdlength_offset = buf.size();
    buf.push_back(0x00);
    buf.push_back(0x00);
    size_t rdata_start = buf.size();
    buf.push_back(static_cast<std::uint8_t>(preference >> 8));
    buf.push_back(static_cast<std::uint8_t>(preference & 0xFF));
    encode_name(buf, mx_target);
    uint16_t rdlength = static_cast<uint16_t>(buf.size() - rdata_start);
    buf[rdlength_offset] = static_cast<uint8_t>(rdlength >> 8);
    buf[rdlength_offset + 1] = static_cast<uint8_t>(rdlength & 0xFF);
    return buf;
}

std::vector<std::uint8_t> make_soa_response(std::uint16_t txid, std::string_view mname, std::string_view rname,
                                            std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x06);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x06);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));
    size_t rdlength_offset = buf.size();
    buf.push_back(0x00);
    buf.push_back(0x00);
    size_t rdata_start = buf.size();
    encode_name(buf, mname);
    encode_name(buf, rname);
    write_u32_be_bytes(buf, 2024010100U);
    write_u32_be_bytes(buf, 3600U);
    write_u32_be_bytes(buf, 900U);
    write_u32_be_bytes(buf, 604800U);
    write_u32_be_bytes(buf, 86400U);
    uint16_t rdlength = static_cast<uint16_t>(buf.size() - rdata_start);
    buf[rdlength_offset] = static_cast<uint8_t>(rdlength >> 8);
    buf[rdlength_offset + 1] = static_cast<uint8_t>(rdlength & 0xFF);
    return buf;
}

std::vector<std::uint8_t> make_srv_response(std::uint16_t txid, std::uint16_t priority, std::uint16_t weight,
                                            std::uint16_t port, std::string_view target, std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x21);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x21);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));
    size_t rdlength_offset = buf.size();
    buf.push_back(0x00);
    buf.push_back(0x00);
    size_t rdata_start = buf.size();
    buf.push_back(static_cast<std::uint8_t>(priority >> 8));
    buf.push_back(static_cast<std::uint8_t>(priority & 0xFF));
    buf.push_back(static_cast<std::uint8_t>(weight >> 8));
    buf.push_back(static_cast<std::uint8_t>(weight & 0xFF));
    buf.push_back(static_cast<std::uint8_t>(port >> 8));
    buf.push_back(static_cast<std::uint8_t>(port & 0xFF));
    encode_name(buf, target);
    uint16_t rdlength = static_cast<uint16_t>(buf.size() - rdata_start);
    buf[rdlength_offset] = static_cast<uint8_t>(rdlength >> 8);
    buf[rdlength_offset + 1] = static_cast<uint8_t>(rdlength & 0xFF);
    return buf;
}

/// Build a response with a single answer record of the given type and
/// raw RDATA bytes.  `declared_rdlen` overrides the RDLENGTH field
/// (defaults to the actual RDATA size) — used to build malformed records.
std::vector<std::uint8_t> make_response_with_rdata(std::uint16_t type, const std::vector<std::uint8_t>& rdata,
                                                   std::size_t declared_rdlen = std::string::npos) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    // Answer: name pointer + type + class + ttl + rdlength + rdata.
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(static_cast<std::uint8_t>(type >> 8));
    buf.push_back(static_cast<std::uint8_t>(type & 0xFF));
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    const auto rdlen = declared_rdlen == std::string::npos ? rdata.size() : declared_rdlen;
    buf.push_back(static_cast<std::uint8_t>(rdlen >> 8));
    buf.push_back(static_cast<std::uint8_t>(rdlen & 0xFF));
    buf.insert(buf.end(), rdata.begin(), rdata.end());
    return buf;
}

std::vector<std::uint8_t> make_authority_response(std::uint16_t txid, std::string_view /*ns_name*/,
                                                  std::string_view ns_target, std::uint32_t ttl = 300) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    write_u16_be(buf, 8, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));
    buf.push_back(0x00);
    buf.push_back(0x04);
    buf.push_back(1);
    buf.push_back(2);
    buf.push_back(3);
    buf.push_back(4);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x02);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(static_cast<std::uint8_t>(ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(ttl & 0xFF));
    size_t rdlength_offset = buf.size();
    buf.push_back(0x00);
    buf.push_back(0x00);
    size_t rdata_start = buf.size();
    encode_name(buf, ns_target);
    uint16_t rdlength = static_cast<uint16_t>(buf.size() - rdata_start);
    buf[rdlength_offset] = static_cast<uint8_t>(rdlength >> 8);
    buf[rdlength_offset + 1] = static_cast<uint8_t>(rdlength & 0xFF);
    return buf;
}

std::vector<std::uint8_t> make_edns_response(std::uint16_t txid, bool with_options = false) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, txid);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    write_u16_be(buf, 10, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x04);
    buf.push_back(1);
    buf.push_back(2);
    buf.push_back(3);
    buf.push_back(4);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x29);
    buf.push_back(0x10);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x80);
    buf.push_back(0x00);
    if (with_options) {
        buf.push_back(0x00);
        buf.push_back(0x04);
        buf.push_back(0x00);
        buf.push_back(0x01);
        buf.push_back(0x00);
        buf.push_back(0x00);
    } else {
        buf.push_back(0x00);
        buf.push_back(0x00);
    }
    return buf;
}

// ===========================================================================
}  // anonymous namespace

// ===========================================================================
// A record parsing
// ===========================================================================

TEST(DnsParserTest, ForeignOwnersAndClassesAreNotQueryAnswers) {
    const auto original = make_a_response(0x1234, {192, 0, 2, 1});
    const auto owner = original.size() - 16;
    for (const bool foreign_owner : {false, true}) {
        auto wire = original;
        if (foreign_owner) {
            std::vector<std::uint8_t> name;
            encode_name(name, "foreign.test");
            wire.erase(wire.begin() + static_cast<std::ptrdiff_t>(owner),
                       wire.begin() + static_cast<std::ptrdiff_t>(owner + 2));
            wire.insert(wire.begin() + static_cast<std::ptrdiff_t>(owner), name.begin(), name.end());
        } else {
            wire[owner + 5] = 3;  // CH, not IN.
        }
        EXPECT_TRUE(dns::RecordParser::parse_strings(wire, "example.com", dns::RecordType::A).records.empty());
        EXPECT_TRUE(dns::RecordParser::parse_response(wire, "example.com", dns::RecordType::A).answers.empty());
    }
    EXPECT_EQ(dns::RecordParser::parse_strings(original, "EXAMPLE.COM.", dns::RecordType::A).records,
              (std::vector<std::string>{"192.0.2.1"}));
}

TEST(DnsParserTest, ExtendedRcodePreservesAllTwelveBitsInBothEntryPoints) {
    constexpr std::array<std::uint16_t, 3> RCODES{16, 256, 4095};
    for (const std::uint16_t code : RCODES) {
        auto wire = make_a_response(0x1234, {192, 0, 2, 1});
        wire[3] = static_cast<std::uint8_t>(0x80 | (code & 15));
        wire[11] = 1;
        const std::vector<std::uint8_t> opt{0, 0, 41, 0x10, 0, static_cast<std::uint8_t>(code >> 4), 0, 0, 0, 0, 0};
        wire.insert(wire.end(), opt.begin(), opt.end());
        const auto fast = dns::RecordParser::parse_strings(wire, "example.com", dns::RecordType::A);
        const auto full = dns::RecordParser::parse_response(wire, "example.com", dns::RecordType::A);
        EXPECT_EQ(static_cast<std::uint16_t>(fast.rcode), code);
        EXPECT_EQ(fast.rcode, full.rcode);
        EXPECT_TRUE(fast.records.empty());
        EXPECT_TRUE(full.answers.empty());
    }
}

TEST(DnsParserTest, BothEntryPointsRejectMalformedEdnsOptions) {
    for (const auto& data : {std::vector<std::uint8_t>{0, 12, 0, 10}, std::vector<std::uint8_t>{0, 12, 0}}) {
        auto wire = make_a_response(0x1234, {192, 0, 2, 1});
        wire[11] = 1;
        wire.insert(wire.end(), {0, 0, 41, 0x10, 0, 0, 0, 0, 0, 0, static_cast<std::uint8_t>(data.size())});
        wire.insert(wire.end(), data.begin(), data.end());
        EXPECT_THROW(
            { [[maybe_unused]] const auto parsed = dns::RecordParser::parse_strings(wire); }, DnsLookupException);
        EXPECT_THROW(
            { [[maybe_unused]] const auto parsed = dns::RecordParser::parse_response(wire); }, DnsLookupException);
    }
}

TEST(DnsParserTest, ReferralWithoutFinalRecordsIsNotNodata) {
    auto wire = make_ns_response(0x1234, "ns.example.com");
    wire[7] = 0;  // NS is in authority, not the answer section.
    wire[9] = 1;
    EXPECT_THROW(
        {
            [[maybe_unused]] const auto parsed =
                dns::RecordParser::parse_strings(wire, "example.com", dns::RecordType::A);
        },
        DnsLookupException);
    EXPECT_THROW(
        {
            [[maybe_unused]] const auto parsed =
                dns::RecordParser::parse_response(wire, "example.com", dns::RecordType::A);
        },
        DnsLookupException);
}

TEST(DnsParserTest, CnameWorkIsBoundedToSixteenHops) {
    for (const unsigned hops : {16U, 17U}) {
        auto wire = make_cname_response(0x1234, "alias0.example.com");
        for (unsigned i = 1; i < hops; ++i) {
            encode_name(wire, "alias" + std::to_string(i - 1) + ".example.com");
            wire.insert(wire.end(), {0, 5, 0, 1, 0, 0, 0, 60, 0, 0});
            const auto length_offset = wire.size() - 2;
            const auto start = wire.size();
            encode_name(wire, "alias" + std::to_string(i) + ".example.com");
            write_u16_be(wire, length_offset, static_cast<std::uint16_t>(wire.size() - start));
        }
        encode_name(wire, "alias" + std::to_string(hops - 1) + ".example.com");
        wire.insert(wire.end(), {0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 0, 2, 7});
        write_u16_be(wire, 6, static_cast<std::uint16_t>(hops + 1));
        if (hops == 16) {
            const auto parsed = dns::RecordParser::parse_strings(wire, "www.example.com", dns::RecordType::A);
            ASSERT_EQ(parsed.records.size(), 1U);
            EXPECT_EQ(parsed.records.front(), "192.0.2.7");
        } else {
            EXPECT_THROW(
                {
                    [[maybe_unused]] const auto result =
                        dns::RecordParser::parse_strings(wire, "www.example.com", dns::RecordType::A);
                },
                DnsLookupException);
        }
    }
}

TEST(DnsParserTest, QueryAnswerRejectsCnameCycles) {
    const auto wire = make_cname_response(0x1234, "WWW.EXAMPLE.COM.");
    EXPECT_THROW(
        {
            [[maybe_unused]] const auto parsed =
                dns::RecordParser::parse_strings(wire, "www.example.com", dns::RecordType::A);
        },
        DnsLookupException);
    EXPECT_THROW(
        {
            [[maybe_unused]] const auto parsed =
                dns::RecordParser::parse_response(wire, "www.example.com", dns::RecordType::A);
        },
        DnsLookupException);
}

TEST(DnsParserTest, ParseSingleARecord) {
    auto response = make_a_response(0x1234, {192, 168, 1, 1});
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "192.168.1.1");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseLoopbackRecord) {
    auto response = make_a_response(0x5678, {127, 0, 0, 1});
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "127.0.0.1");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseDnsServerRecord) {
    auto response = make_a_response(0x9ABC, {8, 8, 8, 8});
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "8.8.8.8");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// AAAA record parsing
// ===========================================================================

TEST(DnsParserTest, ParseSingleAaaaRecord) {
    auto response = make_aaaa_response(0x1234, {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
    EXPECT_FALSE(parsed.records[0].empty());
}

TEST(DnsParserTest, ParseLoopbackAaaa) {
    auto response = make_aaaa_response(0x1234, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "::1");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// TXT record parsing
// ===========================================================================

TEST(DnsParserTest, ParseTxtRecord) {
    auto response = make_txt_response(0x1234, "hello=world");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "hello=world");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseEmptyTxtRecord) {
    auto response = make_txt_response(0x1234, "");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_TRUE(parsed.records[0].empty());
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// CNAME record parsing
// ===========================================================================

TEST(DnsParserTest, ParseCnameRecord) {
    auto response = make_cname_response(0x1234, "target.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "target.example.com");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// parse_strings type_filter — CNAME chains and off-type records are skipped
// ===========================================================================

TEST(DnsParserTest, ParseStrings_TypeFilter_KeepsOnlyMatchingRecords) {
    // An A query on a CNAME'd name answers [CNAME, A]: only the A record is a
    // result — the CNAME value is a hostname, not an address.
    auto response = make_cname_chain_response(0x1234, "target.example.net", {203, 0, 113, 7});
    auto parsed = dns::RecordParser::parse_strings(response, "www.example.com", dns::RecordType::A);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "203.0.113.7");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseStrings_WithoutFilter_ReturnsEveryRecord) {
    auto response = make_cname_chain_response(0x1234, "target.example.net", {203, 0, 113, 7});
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 2U);
    EXPECT_EQ(parsed.records[0], "target.example.net");
    EXPECT_EQ(parsed.records[1], "203.0.113.7");
}

TEST(DnsParserTest, CnameWithNegativeSoaEvidenceCanYieldNodata) {
    auto wire = make_cname_response(0x1234, "target.example.net");
    wire[9] = 1;
    std::vector<std::uint8_t> soa;
    encode_name(soa, "example.net");
    soa.insert(soa.end(), {0, 6, 0, 1, 0, 0, 0, 60, 0, 22});
    soa.resize(soa.size() + 22, 0);  // Two root names plus five 32-bit SOA fields.
    wire.insert(wire.end(), soa.begin(), soa.end());
    EXPECT_TRUE(dns::RecordParser::parse_strings(wire, "www.example.com", dns::RecordType::A).records.empty());
    EXPECT_TRUE(dns::RecordParser::parse_response(wire, "www.example.com", dns::RecordType::A).answers.empty());
}

TEST(DnsParserTest, CnameOnlyIsIncompleteNotNodata) {
    const auto response = make_cname_response(0x1234, "target.example.net");
    EXPECT_THROW(
        {
            [[maybe_unused]] const auto parsed =
                dns::RecordParser::parse_strings(response, "www.example.com", dns::RecordType::A);
        },
        DnsLookupException);
    EXPECT_THROW(
        {
            [[maybe_unused]] const auto parsed =
                dns::RecordParser::parse_response(response, "www.example.com", dns::RecordType::A);
        },
        DnsLookupException);
}

TEST(DnsParserTest, ParseStrings_TypeFilter_OffTypeRecordsAreSkipped) {
    auto response = make_a_response(0x1234, {192, 0, 2, 1});
    auto parsed = dns::RecordParser::parse_strings(response, "example.com", dns::RecordType::AAAA);
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
    EXPECT_TRUE(parsed.records.empty());
}

// ===========================================================================
// Record count
// ===========================================================================

TEST(DnsParserTest, RecordCount_ReturnsCorrectCount) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 2);

    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    for (int i = 0; i < 2; ++i) {
        buf.push_back(0xC0);
        buf.push_back(0x0C);
        buf.push_back(0x00);
        buf.push_back(0x01);
        buf.push_back(0x00);
        buf.push_back(0x01);
        buf.push_back(0x00);
        buf.push_back(0x00);
        buf.push_back(0x01);
        buf.push_back(0x2C);
        buf.push_back(0x00);
        buf.push_back(0x04);
        buf.push_back(10);
        buf.push_back(0);
        buf.push_back(0);
        buf.push_back(static_cast<std::uint8_t>(i + 1));
    }

    dns::RecordParser parser(buf);
    EXPECT_EQ(parser.record_count(), 2U);

    auto parsed = dns::RecordParser::parse_strings(buf);
    ASSERT_EQ(parsed.records.size(), 2U);
    EXPECT_EQ(parsed.records[0], "10.0.0.1");
    EXPECT_EQ(parsed.records[1], "10.0.0.2");
}

// ===========================================================================
// Error handling
// ===========================================================================

TEST(DnsParserTest, InvalidPacket_ThrowsDnsLookupException) {
    std::vector<std::uint8_t> garbage = {0, 1, 2, 3, 4, 5};
    EXPECT_THROW((dns::RecordParser{garbage}), DnsLookupException);
}

TEST(DnsParserTest, EmptyBuffer_Throws) {
    EXPECT_THROW(dns::RecordParser(std::span<const std::uint8_t>{}), DnsLookupException);
}

// ===========================================================================
// NS record parsing (type 2)
// ===========================================================================

TEST(DnsParserTest, ParseNsRecord) {
    auto response = make_ns_response(0x1234, "ns1.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "ns1.example.com");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseNsRecord_SubdomainTarget) {
    auto response = make_ns_response(0x5678, "dns.server.example.org");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "dns.server.example.org");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// RCODE from flags
// ===========================================================================

TEST(DnsParserTest, RcodeNxdomain) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x83;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    auto parsed = dns::RecordParser::parse_strings(buf);
    EXPECT_EQ(parsed.rcode, dns::Rcode::NXDOMAIN);
    EXPECT_TRUE(parsed.records.empty());
}

TEST(DnsParserTest, RcodeServfail) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x82;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    auto parsed = dns::RecordParser::parse_strings(buf);
    EXPECT_EQ(parsed.rcode, dns::Rcode::SERVFAIL);
    EXPECT_TRUE(parsed.records.empty());
}

TEST(DnsParserTest, RcodeRefused) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x85;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    auto parsed = dns::RecordParser::parse_strings(buf);
    EXPECT_EQ(parsed.rcode, dns::Rcode::REFUSED);
    EXPECT_TRUE(parsed.records.empty());
}

// ===========================================================================
// Empty response and edge cases (works with both backends)
// ===========================================================================

TEST(DnsParserTest, NoRecords_EmptyResponse) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    auto parsed = dns::RecordParser::parse_strings(buf);
    EXPECT_TRUE(parsed.records.empty());
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, LargeTtl) {
    auto response = make_a_response(0x1234, {192, 168, 1, 1}, 2147483647U);
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "192.168.1.1");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// PTR record parsing (type 12)
// ===========================================================================

TEST(DnsParserTest, ParsePtrRecord) {
    auto response = make_ptr_response(0x1234, "target.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "target.example.com");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParsePtrRecord_ArpaDomain) {
    auto response = make_ptr_response(0x5678, "host-1.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "host-1.example.com");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// MX record parsing (type 15)
// ===========================================================================

TEST(DnsParserTest, ParseMxRecord) {
    auto response = make_mx_response(0x1234, 10, "mail.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "10 mail.example.com");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseMxRecord_LowPreference) {
    auto response = make_mx_response(0x5678, 0, "mx-primary.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "0 mx-primary.example.com");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseMxRecord_HighPreference) {
    auto response = make_mx_response(0x9ABC, 65535, "backup-mail.example.org");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "65535 backup-mail.example.org");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// SOA record parsing (type 6)
// ===========================================================================

TEST(DnsParserTest, ParseSoaRecord) {
    auto response = make_soa_response(0x1234, "ns1.example.com", "admin.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "ns1.example.com admin.example.com 2024010100 3600 900 604800 86400");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseSoaRecord_LongNames) {
    auto response = make_soa_response(0x5678, "very-long-primary-name.internal.example.com",
                                      "hostmaster.very-long-primary-name.internal.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0],
              "very-long-primary-name.internal.example.com "
              "hostmaster.very-long-primary-name.internal.example.com "
              "2024010100 3600 900 604800 86400");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// SRV record parsing (type 33)
// ===========================================================================

TEST(DnsParserTest, ParseSrvRecord) {
    auto response = make_srv_response(0x1234, 10, 20, 8080, "srv.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "10 20 8080 srv.example.com");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseSrvRecord_ZeroValues) {
    auto response = make_srv_response(0x5678, 0, 0, 53, "srv.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "0 0 53 srv.example.com");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParseSrvRecord_MaxValues) {
    auto response = make_srv_response(0x9ABC, 65535, 65535, 65535, "srv.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "65535 65535 65535 srv.example.com");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// EDNS0 parsing
// ===========================================================================

TEST(DnsParserTest, Edns0_Detected) {
    auto response = make_edns_response(0x1234, false);
    dns::RecordParser parser(response);
    const auto& msg = parser.message();
    EXPECT_EQ(msg.arcount, 1U);
    const auto& edns = parser.edns();
    if (edns.has_value()) {
        EXPECT_EQ(edns->udp_payload_size, 4096U);
        EXPECT_TRUE(edns->dnssec_ok);
        EXPECT_EQ(edns->version, 0U);
        EXPECT_EQ(edns->extended_rcode, 0U);
    }
    EXPECT_EQ(msg.additionals.size(), 1U);
    EXPECT_EQ(msg.additionals[0].type, static_cast<std::uint16_t>(dns::RecordType::OPT));
}

TEST(DnsParserTest, Edns0_WithOptions) {
    auto response = make_edns_response(0x5678, true);
    dns::RecordParser parser(response);
    const auto& msg = parser.message();
    EXPECT_EQ(msg.arcount, 1U);
    EXPECT_EQ(msg.additionals.size(), 1U);
    EXPECT_EQ(msg.additionals[0].type, static_cast<std::uint16_t>(dns::RecordType::OPT));
    const auto& edns = parser.edns();
    if (edns.has_value()) {
        EXPECT_EQ(edns->options.size(), 1U);
        EXPECT_EQ(edns->options[0].code, 1U);
        EXPECT_TRUE(edns->options[0].data.empty());
    }
}

// ===========================================================================
// decompress_name error paths
// ===========================================================================

TEST(DnsParserTest, DecompressName_TruncatedPointer_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    buf.push_back(0xC0);
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

TEST(DnsParserTest, DecompressName_PointerCycle_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x04);
    buf.push_back(1);
    buf.push_back(2);
    buf.push_back(3);
    buf.push_back(4);
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

TEST(DnsParserTest, DecompressName_TooManyIndirections_Throws) {
    const size_t chain_start = 100;
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    buf.push_back(0xC0);
    buf.push_back(static_cast<std::uint8_t>(chain_start));
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    while (buf.size() < chain_start)
        buf.push_back(0x00);
    for (int i = 0; i < 33; ++i) {
        uint8_t off = static_cast<uint8_t>(buf.size());
        buf.push_back(0xC0);
        buf.push_back(static_cast<uint8_t>(off + 2));
    }
    buf.push_back(0x00);
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

TEST(DnsParserTest, DecompressName_LabelTooLong_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    buf.push_back(100);
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

TEST(DnsParserTest, DecompressName_LabelExtendsPastWire_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    buf.push_back(0xC0);
    buf.push_back(100);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    while (buf.size() < 100)
        buf.push_back(0x00);
    buf.push_back(50);
    for (int i = 0; i < 10; ++i)
        buf.push_back('a');
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

// ===========================================================================
// parse_message error paths
// ===========================================================================

TEST(DnsParserTest, PacketTooShort_Throws) {
    std::vector<std::uint8_t> too_short = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    EXPECT_THROW((dns::RecordParser{too_short}), DnsLookupException);
}

TEST(DnsParserTest, QuestionSectionTruncated_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

// ===========================================================================
// RDATA bounds enforcement
// ===========================================================================

TEST(DnsParserTest, ParseMxRecord_ShortRdata_Throws) {
    // MX requires at least 2 (preference) + 1 (root label) bytes.
    auto response = make_response_with_rdata(static_cast<std::uint16_t>(dns::RecordType::MX), {0x00});
    EXPECT_THROW((void) (dns::RecordParser::parse_strings(response)), DnsLookupException);
}

TEST(DnsParserTest, ParseSoaRecord_ShortRdata_Throws) {
    // SOA requires 2 names + 20 bytes of integers.
    auto response = make_response_with_rdata(static_cast<std::uint16_t>(dns::RecordType::SOA), {0x00, 0x00});
    EXPECT_THROW((void) (dns::RecordParser::parse_strings(response)), DnsLookupException);
}

TEST(DnsParserTest, ParseSrvRecord_ShortRdata_Throws) {
    // SRV requires 6 fixed bytes + at least a root label.
    auto response = make_response_with_rdata(static_cast<std::uint16_t>(dns::RecordType::SRV), {0x00, 0x00});
    EXPECT_THROW((void) (dns::RecordParser::parse_strings(response)), DnsLookupException);
}

TEST(DnsParserTest, ParseSoaRecord_NamesPastRdata_Throws) {
    // RDATA declares 22 bytes, but the MNAME wire encoding is 28 bytes —
    // the record's declared length does not match its content.
    std::vector<std::uint8_t> mname;
    encode_name(mname, "very-long-name.example.com");
    auto response = make_response_with_rdata(static_cast<std::uint16_t>(dns::RecordType::SOA), mname, 22);
    EXPECT_THROW((void) (dns::RecordParser::parse_strings(response)), DnsLookupException);
}

TEST(DnsParserTest, DecompressName_ExpandedTooLong_Throws) {
    // A pointer chain that expands past the RFC 1035 §2.3.4 255-octet limit.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    // Answer name: three 63-byte labels (189 chars), then a pointer to a
    // second three-63-byte-label name at the end of the message.
    const size_t name_start = buf.size();
    for (int i = 0; i < 3; ++i) {
        buf.push_back(63);
        buf.insert(buf.end(), 63, static_cast<std::uint8_t>('a' + i));
    }
    buf.push_back(0xC0);  // pointer placeholder (2 bytes)
    buf.push_back(0x00);

    // Rest of the answer record (parsing aborts before RDATA matters).
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x00);

    // Target name: three 63-byte labels + root, at the end of the message.
    const size_t target_pos = buf.size();
    for (int i = 0; i < 3; ++i) {
        buf.push_back(63);
        buf.insert(buf.end(), 63, static_cast<std::uint8_t>('d' + i));
    }
    buf.push_back(0x00);

    // Patch the pointer to the target position.
    buf[name_start + 193] = static_cast<std::uint8_t>(target_pos >> 8);
    buf[name_start + 194] = static_cast<std::uint8_t>(target_pos & 0xFF);

    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

TEST(DnsParserTest, RrHeaderTruncated_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

TEST(DnsParserTest, RdataTruncated_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0xFF);
    buf.push_back(1);
    buf.push_back(2);
    buf.push_back(3);
    buf.push_back(4);
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

// ===========================================================================
// rdata_to_string error paths
// ===========================================================================

TEST(DnsParserTest, InvalidARdata_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x02);
    buf.push_back(0x00);
    buf.push_back(0x01);
    EXPECT_THROW(static_cast<void>(dns::RecordParser::parse_strings(buf)), DnsLookupException);
}

TEST(DnsParserTest, InvalidAaaaRdata_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x1C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x1C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x04);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    EXPECT_THROW(static_cast<void>(dns::RecordParser::parse_strings(buf)), DnsLookupException);
}

TEST(DnsParserTest, UnsupportedRecordType_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0xFF);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0xFF);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x02);
    buf.push_back(0x00);
    buf.push_back(0x01);
    EXPECT_THROW(static_cast<void>(dns::RecordParser::parse_strings(buf)), DnsLookupException);
}

// ===========================================================================
// format_txt error path
// ===========================================================================

TEST(DnsParserTest, TruncatedTxtSegment_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x10);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x10);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x02);
    buf.push_back(10);
    buf.push_back('a');
    EXPECT_THROW(static_cast<void>(dns::RecordParser::parse_strings(buf)), DnsLookupException);
}

// ===========================================================================
// Authority records
// ===========================================================================

TEST(DnsParserTest, AuthorityRecords_Parsed) {
    auto response = make_authority_response(0x1234, "example.com", "ns1.example.com");
    dns::RecordParser parser(response);
    const auto& msg = parser.message();
    EXPECT_EQ(msg.nscount, 1U);
    EXPECT_EQ(msg.authorities.size(), 1U);
    EXPECT_EQ(msg.authorities[0].type, static_cast<std::uint16_t>(dns::RecordType::NS));
    EXPECT_EQ(msg.authorities[0].name, "example.com");
}

TEST(DnsParserTest, AuthorityRecords_AnswerStillWorks) {
    auto response = make_authority_response(0x1234, "example.com", "ns1.example.com");
    auto parsed = dns::RecordParser::parse_strings(response);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "1.2.3.4");
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// decompress_name error paths
// ===========================================================================

TEST(DnsParserTest, DecompressName_PastWireEnd_Throws) {
    // A pointer that jumps beyond the wire length.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    // Encode a question with a name that contains a pointer to past wire end.
    // QNAME: pointer 0xC0 0xFF (offset 255, beyond packet)
    buf.push_back(0xC0);
    buf.push_back(0xFF);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    // Answer with pointer to the same broken QNAME pointer.
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x04);
    buf.push_back(0xC0);
    buf.push_back(0x00);
    buf.push_back(0x02);
    buf.push_back(0x01);
    EXPECT_THROW(static_cast<void>(dns::RecordParser::parse_strings(buf)), DnsLookupException);
}

// ===========================================================================
// Multiple TXT segments
// ===========================================================================

TEST(DnsParserTest, MultiSegmentTxtRecord) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x10);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x10);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    // RDATA: two character-strings: "hello" + "world"
    uint16_t rdlen = 1 + 5 + 1 + 5;
    buf.push_back(static_cast<uint8_t>(rdlen >> 8));
    buf.push_back(static_cast<uint8_t>(rdlen & 0xFF));
    // "hello"
    buf.push_back(5);
    buf.push_back('h');
    buf.push_back('e');
    buf.push_back('l');
    buf.push_back('l');
    buf.push_back('o');
    // "world"
    buf.push_back(5);
    buf.push_back('w');
    buf.push_back('o');
    buf.push_back('r');
    buf.push_back('l');
    buf.push_back('d');
    auto parsed = dns::RecordParser::parse_strings(buf);
    ASSERT_EQ(parsed.records.size(), 1U);
    EXPECT_EQ(parsed.records[0], "hello world");
}

// ===========================================================================
// parse_response / parse_strings with non-NOERROR rcode
// ===========================================================================

TEST(DnsParserTest, ParseResponse_Servfail_ReturnsEmpty) {
    // SERVFAIL (rcode=2) — parse_response should return empty answers.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;             // QR=1, OPCODE=0, AA=0, TC=0, RD=1
    buf[3] = 0x82;             // RA=1, rcode=2 (SERVFAIL)
    write_u16_be(buf, 4, 1);   // QDCOUNT=1
    write_u16_be(buf, 6, 0);   // ANCOUNT=0
    write_u16_be(buf, 8, 0);   // NSCOUNT=0
    write_u16_be(buf, 10, 0);  // ARCOUNT=0
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    auto parsed = dns::RecordParser::parse_response(buf);
    EXPECT_EQ(parsed.rcode, dns::Rcode::SERVFAIL);
    EXPECT_TRUE(parsed.answers.empty());
}

TEST(DnsParserTest, ParseStrings_Nxdomain_ReturnsEmpty) {
    // NXDOMAIN (rcode=3) — parse_strings should return no records.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x5678);
    buf[2] = 0x81;
    buf[3] = 0x83;  // rcode=3 (NXDOMAIN)
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    write_u16_be(buf, 8, 0);
    write_u16_be(buf, 10, 0);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    auto parsed = dns::RecordParser::parse_strings(buf);
    EXPECT_EQ(parsed.rcode, dns::Rcode::NXDOMAIN);
    EXPECT_TRUE(parsed.records.empty());
}

// ===========================================================================
// Flag parsing
// ===========================================================================

TEST(DnsParserTest, ParsesTcFlag) {
    // TC (truncation) flag set.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81 | 0x02;  // QR=1, TC=1, RD=1
    buf[3] = 0x80;         // RA=1, rcode=0
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    dns::RecordParser parser(buf);
    EXPECT_TRUE(parser.message().tc);
    EXPECT_FALSE(parser.message().aa);  // AA not set
    EXPECT_TRUE(parser.message().rd);
    EXPECT_TRUE(parser.message().ra);
    EXPECT_EQ(parser.message().rcode, dns::Rcode::NOERROR);
}

TEST(DnsParserTest, ParsesAaFlag) {
    // AA (authoritative answer) flag set.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x9ABC);
    buf[2] = 0x85;  // QR=1, AA=1, RD=1
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    dns::RecordParser parser(buf);
    EXPECT_TRUE(parser.message().aa);
    EXPECT_FALSE(parser.message().tc);
}

// ===========================================================================
// parse_record out-of-bounds
// ===========================================================================

TEST(DnsParserTest, ParseRecord_OutOfBounds_Throws) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    // Answer: A record for example.com
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x04);
    buf.push_back(0xC0);
    buf.push_back(0x00);
    buf.push_back(0x02);
    buf.push_back(0x01);

    dns::RecordParser parser(buf);
    // Valid index 0 should work.
    EXPECT_NO_THROW(static_cast<void>(parser.parse_record(0)));
    // Index 1 is out of bounds (ancount = 1).
    EXPECT_THROW(static_cast<void>(parser.parse_record(1)), DnsLookupException);
}

// ===========================================================================
// decompress_name — mixed label + pointer
// ===========================================================================

TEST(DnsParserTest, DecompressName_MixedLabelAndPointer) {
    // QNAME uses inline label for first component, then pointer to a
    // base name elsewhere in the packet.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 0);
    // Encode "sub" + pointer (0xC022) to "example.com" at offset 22.
    // Offset 12: label_len=3, "sub"
    buf.push_back(3);
    buf.push_back('s');
    buf.push_back('u');
    buf.push_back('b');
    // Pointer to offset 22
    buf.push_back(0xC0);
    buf.push_back(22);
    // QTYPE + QCLASS
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    // Base name "example.com" at offset 22
    // Ensure we reach offset 22
    while (buf.size() < 22)
        buf.push_back(0x00);
    buf.push_back(7);
    buf.push_back('e');
    buf.push_back('x');
    buf.push_back('a');
    buf.push_back('m');
    buf.push_back('p');
    buf.push_back('l');
    buf.push_back('e');
    buf.push_back(3);
    buf.push_back('c');
    buf.push_back('o');
    buf.push_back('m');
    buf.push_back(0);

    dns::RecordParser parser(buf);
    EXPECT_EQ(parser.message().questions.size(), 1U);
    EXPECT_EQ(parser.message().questions[0].qname, "sub.example.com");
}

// ===========================================================================
// Zero-count edge cases
// ===========================================================================

TEST(DnsParserTest, ZeroQuestionCount_DoesNotCrash) {
    // QDCOUNT=0, ANCOUNT=0 — valid response with no questions or answers.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x80;  // QR=1
    buf[3] = 0x80;
    write_u16_be(buf, 4, 0);   // QDCOUNT=0
    write_u16_be(buf, 6, 0);   // ANCOUNT=0
    write_u16_be(buf, 8, 0);   // NSCOUNT=0
    write_u16_be(buf, 10, 0);  // ARCOUNT=0

    dns::RecordParser parser(buf);
    EXPECT_TRUE(parser.message().questions.empty());
    EXPECT_TRUE(parser.message().answers.empty());
}

TEST(DnsParserTest, ZeroAnswerCount_ReturnsEmptyResults) {
    // Valid header, one question, zero answers — parse_strings returns nothing.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);  // QDCOUNT=1
    write_u16_be(buf, 6, 0);  // ANCOUNT=0
    write_u16_be(buf, 8, 0);
    write_u16_be(buf, 10, 0);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);

    auto parsed = dns::RecordParser::parse_strings(buf);
    EXPECT_TRUE(parsed.records.empty());
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// parse_response with NOERROR but actual answers
// ===========================================================================

TEST(DnsParserTest, ParseResponse_NoerrorWithAnswers) {
    auto response = make_ptr_response(0x1234, "target.example.com");
    auto parsed = dns::RecordParser::parse_response(response);
    ASSERT_EQ(parsed.answers.size(), 1U);
    EXPECT_EQ(parsed.rcode, dns::Rcode::NOERROR);
}

// ===========================================================================
// RDATA boundary errors — malformed MX/SOA/SRV wire data
// ===========================================================================

TEST(DnsParserTest, ParseMxRecord_NameExtendsPastRdata_Throws) {
    // Preference(2) + label "abc" (5 bytes) — but RDLENGTH claims only 5,
    // so the decoded name ends up past the declared RDATA boundary.
    auto response = make_response_with_rdata(static_cast<std::uint16_t>(dns::RecordType::MX),
                                             {0x00, 0x0A, 0x03, 'a', 'b', 'c', 0x00}, 5);
    EXPECT_THROW((void) (dns::RecordParser::parse_strings(response)), DnsLookupException);
}

TEST(DnsParserTest, ParseSoaRecord_TruncatedRdata_Throws) {
    // mname + rname (10 bytes) followed by only 12 bytes of the required
    // 20 bytes of trailing integers → truncated SOA RDATA.
    std::vector<std::uint8_t> rdata;
    rdata.push_back(0x03);
    rdata.push_back('a');
    rdata.push_back('b');
    rdata.push_back('c');
    rdata.push_back(0x00);
    rdata.push_back(0x03);
    rdata.push_back('d');
    rdata.push_back('e');
    rdata.push_back('f');
    rdata.push_back(0x00);
    rdata.insert(rdata.end(), 12, 0x00);
    auto response = make_response_with_rdata(static_cast<std::uint16_t>(dns::RecordType::SOA), rdata);
    EXPECT_THROW((void) (dns::RecordParser::parse_strings(response)), DnsLookupException);
}

TEST(DnsParserTest, ParseSrvRecord_TargetExtendsPastRdata_Throws) {
    // priority(2)+weight(2)+port(2)+target(5) = 11 bytes, RDLENGTH claims 7.
    auto response = make_response_with_rdata(static_cast<std::uint16_t>(dns::RecordType::SRV),
                                             {0x00, 0x0A, 0x00, 0x14, 0x1F, 0x90, 0x03, 's', 'r', 'v', 0x00}, 7);
    EXPECT_THROW((void) (dns::RecordParser::parse_strings(response)), DnsLookupException);
}

// ===========================================================================
// EDNS0 edge cases
// ===========================================================================

/// Build a response with a single OPT pseudo-record in the additional section.
/// @param opt_name    Wire-format name for the OPT record.
/// @param opt_rdata   OPT RDATA bytes (options).
/// @param opt_ttl     OPT TTL field (carries extended RCODE / version / DO).
std::vector<std::uint8_t> make_custom_edns_response(std::vector<std::uint8_t> opt_name,
                                                    std::vector<std::uint8_t> opt_rdata, std::uint32_t opt_ttl,
                                                    std::uint16_t opt_payload_size = 4096) {
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    write_u16_be(buf, 10, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    // Answer: A record 1.2.3.4.
    buf.push_back(0xC0);
    buf.push_back(0x0C);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x2C);
    buf.push_back(0x00);
    buf.push_back(0x04);
    buf.push_back(1);
    buf.push_back(2);
    buf.push_back(3);
    buf.push_back(4);
    // Additional: OPT.
    buf.insert(buf.end(), opt_name.begin(), opt_name.end());
    buf.push_back(0x00);
    buf.push_back(0x29);  // type OPT (41)
    buf.push_back(static_cast<std::uint8_t>(opt_payload_size >> 8));
    buf.push_back(static_cast<std::uint8_t>(opt_payload_size & 0xFF));  // class (UDP payload)
    buf.push_back(static_cast<std::uint8_t>(opt_ttl >> 24));
    buf.push_back(static_cast<std::uint8_t>(opt_ttl >> 16));
    buf.push_back(static_cast<std::uint8_t>(opt_ttl >> 8));
    buf.push_back(static_cast<std::uint8_t>(opt_ttl & 0xFF));
    buf.push_back(static_cast<std::uint8_t>(opt_rdata.size() >> 8));
    buf.push_back(static_cast<std::uint8_t>(opt_rdata.size() & 0xFF));
    buf.insert(buf.end(), opt_rdata.begin(), opt_rdata.end());
    return buf;
}

TEST(DnsParserTest, Edns0_SmallPayloadSize_ClampedTo512) {
    // RFC 6891 §6.2.3: values lower than 512 (including 0) MUST be treated as 512.
    for (const std::uint16_t raw_size : {std::uint16_t{0}, std::uint16_t{256}}) {
        const auto response = make_custom_edns_response({0x00}, {}, 0x00000000, raw_size);
        dns::RecordParser parser(response);
        ASSERT_TRUE(parser.edns().has_value());
        EXPECT_EQ(parser.edns()->udp_payload_size, 512U);
        const auto parsed = dns::RecordParser::parse_strings(response, "example.com", dns::RecordType::A);
        ASSERT_EQ(parsed.records.size(), 1U);
        EXPECT_EQ(parsed.records[0], "1.2.3.4");
    }
}

TEST(DnsParserTest, Edns0_TruncatedOption_Throws) {
    // OPT option declares length 10 but the RDATA only has 4 bytes.
    auto response = make_custom_edns_response({0x00}, {0x00, 0x01, 0x00, 0x0A}, 0x00000000);
    EXPECT_THROW((dns::RecordParser{response}), DnsLookupException);
}

TEST(DnsParserTest, Edns0_NonRootName_IsRejected) {
    const auto response = make_custom_edns_response({0x03, 'w', 'w', 'w', 0x00}, {}, 0x00000000);
    EXPECT_THROW({ [[maybe_unused]] const auto parser = dns::RecordParser{response}; }, DnsLookupException);
    EXPECT_THROW(
        { [[maybe_unused]] const auto parser = dns::RecordParser::parse_strings(response); }, DnsLookupException);
}

TEST(DnsParserTest, Edns0_ExtendedRcode_Combined) {
    // OPT TTL upper byte carries extended RCODE 1 → final RCODE = 0x10.
    auto response = make_custom_edns_response({0x00}, {}, 0x01000000);
    dns::RecordParser parser(response);
    ASSERT_TRUE(parser.edns().has_value());
    EXPECT_EQ(static_cast<std::uint8_t>(parser.message().rcode), 0x10);
}

// ===========================================================================
// Truncated header sections
// ===========================================================================

TEST(DnsParserTest, QuestionSection_TypeTruncated_Throws) {
    // Question name parses (root label) but QTYPE/QCLASS are cut short.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    buf.push_back(0x00);  // root name
    buf.push_back(0x00);  // 1 byte of QTYPE only — 3 more required
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

TEST(DnsParserTest, AnswerSection_HeaderTruncated_Throws) {
    // Answer name parses (pointer) but the fixed RR header is cut short.
    std::vector<std::uint8_t> buf;
    buf.resize(12, 0);
    write_u16_be(buf, 0, 0x1234);
    buf[2] = 0x81;
    buf[3] = 0x80;
    write_u16_be(buf, 4, 1);
    write_u16_be(buf, 6, 1);
    encode_name(buf, "example.com");
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0x00);
    buf.push_back(0x01);
    buf.push_back(0xC0);
    buf.push_back(0x0C);  // answer name pointer
    buf.push_back(0x00);
    buf.push_back(0x01);  // only TYPE — 10 more bytes required
    EXPECT_THROW((dns::RecordParser{buf}), DnsLookupException);
}

TEST(DnsParserTest, UnsupportedRecordType_ThrowsWithQuestionMark) {
    // Type 0xFE is not in RecordType → magic_enum yields empty → "?" in the
    // error message.
    auto response = make_response_with_rdata(0x00FE, {0x01, 0x02, 0x03});
    EXPECT_THROW(
        {
            try {
                [[maybe_unused]] auto _ = dns::RecordParser::parse_strings(response);
            } catch (const DnsLookupException& e) {
                EXPECT_NE(std::string(e.what()).find("?"), std::string::npos);
                throw;
            }
        },
        DnsLookupException);
}
