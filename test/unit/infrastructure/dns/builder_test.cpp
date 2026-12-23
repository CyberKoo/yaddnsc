//
// Unit tests for dns/wire/builder.h — dns::QueryBuilder.
//
// Tests cover:
//   - Header field encoding (ID, flags, counts)
//   - Question section (single, multiple, QTYPE, QCLASS)
//   - Domain name encoding (single label, multi-label, root, edge cases)
//   - Input validation (empty questions, label > 63, name > 255)
//   - EDNS0 OPT record (basic, options, validation)
//   - Raw QCLASS (mDNS QU bit)
// =============================================================================

#include "infrastructure/dns/codec/builder.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "infrastructure/dns/codec/dns_packet_exception.h"
#include "infrastructure/dns/codec/parser.h"
#include "infrastructure/dns/codec/types.h"

// ===========================================================================
//  Helper: decode a 2-byte big-endian value at offset
// ===========================================================================

namespace {

[[nodiscard]] std::uint16_t read_u16(const std::vector<std::uint8_t>& buf, std::size_t offset) {
    return static_cast<std::uint16_t>((buf[offset] << 8) | buf[offset + 1]);
}

[[nodiscard]] std::uint32_t read_u32(const std::vector<std::uint8_t>& buf, std::size_t offset) {
    return (static_cast<std::uint32_t>(buf[offset]) << 24) | (static_cast<std::uint32_t>(buf[offset + 1]) << 16) |
           (static_cast<std::uint32_t>(buf[offset + 2]) << 8) | static_cast<std::uint32_t>(buf[offset + 3]);
}

/// Verify the 12-byte DNS header matches expected values.
void expect_header(const std::vector<std::uint8_t>& packet, std::uint16_t expected_id, std::uint16_t expected_flags,
                   std::uint16_t expected_qdcount, std::uint16_t expected_ancount, std::uint16_t expected_nscount,
                   std::uint16_t expected_arcount) {
    ASSERT_GE(packet.size(), 12U);
    EXPECT_EQ(read_u16(packet, 0), expected_id);
    EXPECT_EQ(read_u16(packet, 2), expected_flags);
    EXPECT_EQ(read_u16(packet, 4), expected_qdcount);
    EXPECT_EQ(read_u16(packet, 6), expected_ancount);
    EXPECT_EQ(read_u16(packet, 8), expected_nscount);
    EXPECT_EQ(read_u16(packet, 10), expected_arcount);
}

/// Verify "example.com" QNAME at the given offset.
void expect_qname_example_com(const std::vector<std::uint8_t>& packet, std::size_t offset) {
    ASSERT_GE(packet.size(), offset + 13);
    EXPECT_EQ(packet[offset + 0], 7);
    EXPECT_EQ(packet[offset + 1], 'e');
    EXPECT_EQ(packet[offset + 2], 'x');
    EXPECT_EQ(packet[offset + 3], 'a');
    EXPECT_EQ(packet[offset + 4], 'm');
    EXPECT_EQ(packet[offset + 5], 'p');
    EXPECT_EQ(packet[offset + 6], 'l');
    EXPECT_EQ(packet[offset + 7], 'e');
    EXPECT_EQ(packet[offset + 8], 3);
    EXPECT_EQ(packet[offset + 9], 'c');
    EXPECT_EQ(packet[offset + 10], 'o');
    EXPECT_EQ(packet[offset + 11], 'm');
    EXPECT_EQ(packet[offset + 12], 0);
}

}  // anonymous namespace

// ===========================================================================
//  Header flag combinations
// ===========================================================================

TEST(QueryBuilderTest, AaFlag) {
    auto packet = dns::QueryBuilder{}.aa(true).rd(false).add_question("example.com", dns::RecordType::A).build();

    // AA = bit 10 -> 0x0400
    EXPECT_EQ(read_u16(packet, 2), 0x0400);
}

TEST(QueryBuilderTest, TcFlag) {
    auto packet = dns::QueryBuilder{}.tc(true).rd(false).add_question("example.com", dns::RecordType::A).build();

    // TC = bit 9 -> 0x0200
    EXPECT_EQ(read_u16(packet, 2), 0x0200);
}

TEST(QueryBuilderTest, RaFlag) {
    auto packet = dns::QueryBuilder{}.ra(true).rd(false).add_question("example.com", dns::RecordType::A).build();

    // RA = bit 7 -> 0x0080
    EXPECT_EQ(read_u16(packet, 2), 0x0080);
}

TEST(QueryBuilderTest, AllFlagsOff) {
    auto packet = dns::QueryBuilder{}
                      .qr(false)
                      .aa(false)
                      .tc(false)
                      .rd(false)
                      .ra(false)
                      .add_question("example.com", dns::RecordType::A)
                      .build();

    // All flags off -> 0x0000
    EXPECT_EQ(read_u16(packet, 2), 0x0000);
}

// ===========================================================================
//  Default / basic queries
// ===========================================================================

TEST(QueryBuilderTest, DefaultQueryHasRandomIdAndRd) {
    dns::QueryBuilder builder;
    builder.add_question("example.com", dns::RecordType::A);
    auto packet = builder.build();

    // Default: QR=0, OPCODE=0, RD=1 → flags = 0x0100
    expect_header(packet, read_u16(packet, 0), 0x0100, 1, 0, 0, 0);
    EXPECT_GT(packet.size(), 12U);
}

TEST(QueryBuilderTest, DefaultId_IsRandom) {
    // Regression: the default transaction ID must be unpredictable
    // (cryptographically secure).  All 64 IDs being equal is essentially
    // impossible for a 16-bit space (collision probability ~2^-52), so
    // this fails if the ID generator regresses to a constant or a weak
    // single-value source.
    std::vector<std::uint16_t> ids;
    ids.reserve(64);
    for (int i = 0; i < 64; ++i) {
        auto packet = dns::QueryBuilder{}.add_question("example.com", dns::RecordType::A).build();
        ids.push_back(read_u16(packet, 0));
    }

    std::ranges::sort(ids);
    const auto unique_count = std::ranges::unique(ids).begin() - ids.begin();
    EXPECT_GT(unique_count, 1);
}

TEST(QueryBuilderTest, BuildsExampleComA) {
    auto packet = dns::QueryBuilder{}.add_question("example.com", dns::RecordType::A).build();

    expect_qname_example_com(packet, 12);

    // QTYPE = A (1)
    EXPECT_EQ(read_u16(packet, 25), 1);

    // QCLASS = IN (1)
    EXPECT_EQ(read_u16(packet, 27), 1);

    // Total size: header(12) + qname(13) + qtype(2) + qclass(2) = 29
    EXPECT_EQ(packet.size(), 29U);
}

TEST(QueryBuilderTest, BuildsAaaaRecord) {
    auto packet = dns::QueryBuilder{}.add_question("example.com", dns::RecordType::AAAA).build();

    // QTYPE = AAAA (28) = 0x001C
    EXPECT_EQ(read_u16(packet, 25), 28);
}

// ===========================================================================
//  Custom header fields
// ===========================================================================

TEST(QueryBuilderTest, ExplicitIdConstructor_PreservesDefaultsAndSetter) {
    const auto packet = dns::QueryBuilder{0xABCD}.add_question("example.com", dns::RecordType::A).build();
    expect_header(packet, 0xABCD, 0x0100, 1, 0, 0, 0);
    const auto changed = dns::QueryBuilder{0}.id(0x1234).add_question("example.com", dns::RecordType::A).build();
    EXPECT_EQ(read_u16(changed, 0), 0x1234);
}

TEST(QueryBuilderTest, CustomId) {
    auto packet = dns::QueryBuilder{}.id(0xABCD).add_question("example.com", dns::RecordType::A).build();

    EXPECT_EQ(read_u16(packet, 0), 0xABCD);
}

TEST(QueryBuilderTest, QrFlag) {
    auto packet = dns::QueryBuilder{}.qr(true).add_question("example.com", dns::RecordType::A).build();

    // QR = bit 15 → 0x8000 | RD = 0x0100 → 0x8100
    EXPECT_EQ(read_u16(packet, 2), 0x8100);
}

TEST(QueryBuilderTest, AllFlagsSet) {
    auto packet = dns::QueryBuilder{}
                      .qr(true)
                      .aa(true)
                      .tc(true)
                      .rd(true)
                      .ra(true)
                      .add_question("example.com", dns::RecordType::A)
                      .build();

    // QR(0x8000) | AA(0x0400) | TC(0x0200) | RD(0x0100) | RA(0x0080) = 0x8780
    EXPECT_EQ(read_u16(packet, 2), 0x8780);
}

TEST(QueryBuilderTest, OpcodeSetsBits) {
    auto packet = dns::QueryBuilder{}
                      .opcode(1)  // Inverse query (RFC 1035)
                      .add_question("example.com", dns::RecordType::A)
                      .build();

    // OPCODE=1 << 11 = 0x0800 | RD=1 = 0x0100 → flags = 0x0900
    EXPECT_EQ(read_u16(packet, 2), 0x0900);
}

TEST(QueryBuilderTest, QrAndRdControl) {
    // QR=0, RD=1 (default query)
    auto query = dns::QueryBuilder{}.add_question("example.com", dns::RecordType::A).build();
    EXPECT_EQ(read_u16(query, 2), 0x0100);

    // QR=1, RD=0 (response)
    auto resp = dns::QueryBuilder{}.qr(true).rd(false).add_question("example.com", dns::RecordType::A).build();
    EXPECT_EQ(read_u16(resp, 2), 0x8000);
}

// ===========================================================================
//  Multiple questions
// ===========================================================================

TEST(QueryBuilderTest, MultipleQuestions) {
    auto packet = dns::QueryBuilder{}
                      .add_question("example.com", dns::RecordType::A)
                      .add_question("example.com", dns::RecordType::AAAA)
                      .build();

    // QDCOUNT = 2
    EXPECT_EQ(read_u16(packet, 4), 2);

    // ANCOUNT = NSCOUNT = ARCOUNT = 0
    EXPECT_EQ(read_u16(packet, 6), 0);
    EXPECT_EQ(read_u16(packet, 8), 0);
    EXPECT_EQ(read_u16(packet, 10), 0);

    // First question: A record starting at offset 12
    expect_qname_example_com(packet, 12);
    EXPECT_EQ(read_u16(packet, 25), 1);  // QTYPE = A

    // Second question: AAAA record, after first QNAME(13) + QTYPE(2) + QCLASS(2) = 17 bytes
    std::size_t q2_offset = 12 + 13 + 2 + 2;  // = 29
    expect_qname_example_com(packet, q2_offset);
    EXPECT_EQ(read_u16(packet, q2_offset + 13), 28);  // QTYPE = AAAA
}

TEST(QueryBuilderTest, MultipleDifferentNames) {
    auto packet = dns::QueryBuilder{}
                      .add_question("example.com", dns::RecordType::A)
                      .add_question("google.com", dns::RecordType::AAAA)
                      .build();

    EXPECT_EQ(read_u16(packet, 4), 2);

    // First QNAME: \x07example\x03com\x00 (13 bytes, offset 12)
    // First question size: 13 + QTYPE(2) + QCLASS(2) = 17 bytes
    // Second QNAME starts at offset 12 + 17 = 29
    // Second QNAME: \x06google\x03com\x00 (12 bytes: 6+1 + 3+1 + 1 root)
    std::size_t q2_qname_offset = 29;
    std::size_t q2_qname_len = 12;
    ASSERT_GE(packet.size(), q2_qname_offset + q2_qname_len + 4);
    EXPECT_EQ(packet[q2_qname_offset], 6);
    EXPECT_EQ(packet[q2_qname_offset + 1], 'g');

    // QTYPE at offset after QNAME = 29 + 12 = 41
    EXPECT_EQ(read_u16(packet, q2_qname_offset + q2_qname_len), 28) << "QTYPE should be AAAA";

    // QCLASS = IN at offset 43
    EXPECT_EQ(read_u16(packet, q2_qname_offset + q2_qname_len + 2), 1) << "QCLASS should be IN";
}

// ===========================================================================
//  Domain name encoding edge cases
// ===========================================================================

TEST(QueryBuilderTest, SingleLabelName) {
    auto packet = dns::QueryBuilder{}.add_question("localhost", dns::RecordType::A).build();

    // \x09localhost\x00
    ASSERT_GE(packet.size(), 12 + 11);
    EXPECT_EQ(packet[12], 9);
    EXPECT_EQ(packet[13], 'l');
    EXPECT_EQ(packet[14], 'o');
    EXPECT_EQ(packet[15], 'c');
    EXPECT_EQ(packet[16], 'a');
    EXPECT_EQ(packet[17], 'l');
    EXPECT_EQ(packet[18], 'h');
    EXPECT_EQ(packet[19], 'o');
    EXPECT_EQ(packet[20], 's');
    EXPECT_EQ(packet[21], 't');
    EXPECT_EQ(packet[22], 0);
}

TEST(QueryBuilderTest, BareDotEncodesAsRoot) {
    // A single dot is the root domain — should encode as a single \x00 byte
    // inside the query, same as an empty name.
    auto packet = dns::QueryBuilder{}.id(0).rd(false).add_question(".", dns::RecordType::NS).build();

    // QNAME starts at offset 12; root is a single zero byte.
    EXPECT_EQ(packet[12], 0) << "Root label should be a single zero byte";
    // QTYPE at offset 13, QCLASS at offset 15
    EXPECT_EQ(read_u16(packet, 13), 2);  // NS
    // Name length = 1 (root) + 2 (QTYPE) + 2 (QCLASS) = 5
    EXPECT_EQ(packet.size(), 17U);
}

TEST(QueryBuilderTest, TrailingDot) {
    // "example.com." with trailing dot should encode the same way.
    auto packet = dns::QueryBuilder{}.add_question("example.com.", dns::RecordType::A).build();

    // Should produce same encoding as "example.com" (without trailing dot)
    // QNAME: \x07example\x03com\x00
    EXPECT_EQ(packet[12], 7);
    EXPECT_EQ(packet[20], 3);
    EXPECT_EQ(packet[24], 0);
    EXPECT_EQ(packet.size(), 29U);
}

// ===========================================================================
//  Raw QCLASS (mDNS QU bit)
// ===========================================================================

TEST(QueryBuilderTest, RawQclassSetsQuBit) {
    auto packet = dns::QueryBuilder{}
                      .id(0)
                      .rd(false)
                      .add_question_raw_qclass("local", dns::RecordType::A,
                                               static_cast<std::uint16_t>(dns::RecordClass::IN) | 0x8000)
                      .build();

    // QNAME: \x05local\x00 (7 bytes, offset 12)
    // QTYPE at offset 19, QCLASS at offset 21
    EXPECT_EQ(read_u16(packet, 21), 0x8001);  // IN | QU
}

// ===========================================================================
//  EDNS0
// ===========================================================================

TEST(QueryBuilderTest, EdnsSetsArcount) {
    auto packet = dns::QueryBuilder{}.add_question("example.com", dns::RecordType::A).add_edns(4096, 0, false).build();

    // ARCOUNT should be 1 with EDNS0
    EXPECT_EQ(read_u16(packet, 10), 1);
}

TEST(QueryBuilderTest, EdnsOptRecordFields) {
    auto packet = dns::QueryBuilder{}.add_question("example.com", dns::RecordType::A).add_edns(1232, 0, true).build();

    // After the question section: header(12) + qname(13) + qtype(2) + qclass(2) = 29
    std::size_t opt_offset = 29;

    // OPT name: root label (1 byte: 0x00)
    EXPECT_EQ(packet[opt_offset], 0);

    // OPT type: 41 (0x0029)
    EXPECT_EQ(read_u16(packet, opt_offset + 1), 41);

    // OPT class: UDP payload size = 1232 (0x04D0)
    EXPECT_EQ(read_u16(packet, opt_offset + 3), 1232);

    // OPT TTL: version=0, DO=1 → bits 23-16 = 0, bit 15 = 1 → 0x00008000
    EXPECT_EQ(read_u32(packet, opt_offset + 5), 0x00008000U);

    // RDLENGTH = 0 (no options)
    EXPECT_EQ(read_u16(packet, opt_offset + 9), 0);
}

TEST(QueryBuilderTest, EdnsWithoutDnssec) {
    auto packet = dns::QueryBuilder{}.add_question("example.com", dns::RecordType::A).add_edns(4096, 0, false).build();

    std::size_t opt_offset = 29;

    // TTL: version=0, DO=0 → 0x00000000
    EXPECT_EQ(read_u16(packet, opt_offset + 5), 0);
    EXPECT_EQ(read_u16(packet, opt_offset + 7), 0);
}

TEST(QueryBuilderTest, EdnsWithOptions) {
    std::vector<dns::EdnsOption> opts = {
        {1, {0x00, 0x08}},        // code=1, 2 bytes of data
        {2, {0xAA, 0xBB, 0xCC}},  // code=2, 3 bytes of data
    };

    auto packet =
        dns::QueryBuilder{}.add_question("example.com", dns::RecordType::A).add_edns(4096, 0, false, opts).build();

    std::size_t opt_offset = 29;

    // RDLENGTH = (2+2+2) + (2+2+3) = 6 + 7 = 13
    EXPECT_EQ(read_u16(packet, opt_offset + 9), 13);

    // Option 1: code=1, length=2, data=[0x00, 0x08]
    EXPECT_EQ(read_u16(packet, opt_offset + 11), 1);
    EXPECT_EQ(read_u16(packet, opt_offset + 13), 2);
    EXPECT_EQ(packet[opt_offset + 15], 0x00);
    EXPECT_EQ(packet[opt_offset + 16], 0x08);

    // Option 2: code=2, length=3, data=[0xAA, 0xBB, 0xCC]
    EXPECT_EQ(read_u16(packet, opt_offset + 17), 2);
    EXPECT_EQ(read_u16(packet, opt_offset + 19), 3);
    EXPECT_EQ(packet[opt_offset + 21], 0xAA);
    EXPECT_EQ(packet[opt_offset + 22], 0xBB);
    EXPECT_EQ(packet[opt_offset + 23], 0xCC);
}

// ===========================================================================
//  Input validation — exception tests
// ===========================================================================

TEST(QueryBuilderTest, ThrowsOnEmptyQuestion) {
    dns::QueryBuilder builder;
    EXPECT_THROW({ [[maybe_unused]] auto _ = builder.build(); }, DnsPacketException);
}

TEST(QueryBuilderTest, ThrowsOnLabelTooLong) {
    // A single label of 64 characters exceeds the 63-octet limit.
    std::string long_label(64, 'a');
    dns::QueryBuilder builder;
    builder.add_question(long_label, dns::RecordType::A);
    EXPECT_THROW({ [[maybe_unused]] auto _ = builder.build(); }, DnsPacketException);
}

TEST(QueryBuilderTest, ThrowsOnEmptyInteriorLabel) {
    // "a..b" contains an empty label that would emit a zero byte mid-name,
    // silently truncating the wire name at the root terminator.
    dns::QueryBuilder builder;
    builder.add_question("a..b", dns::RecordType::A);
    EXPECT_THROW({ [[maybe_unused]] auto _ = builder.build(); }, DnsPacketException);
}

TEST(QueryBuilderTest, ThrowsOnLeadingDot) {
    dns::QueryBuilder builder;
    builder.add_question(".example.com", dns::RecordType::A);
    EXPECT_THROW({ [[maybe_unused]] auto _ = builder.build(); }, DnsPacketException);
}

TEST(QueryBuilderTest, AcceptsLabelLength63) {
    // Maximum valid label length: 63 characters
    std::string max_label(63, 'a');
    dns::QueryBuilder builder;
    builder.add_question(max_label + ".com", dns::RecordType::A);
    EXPECT_NO_THROW({ [[maybe_unused]] auto _ = builder.build(); });
}

TEST(QueryBuilderTest, ThrowsOnNameTooLong) {
    // Build a name that exceeds 255 octets when encoded.
    std::string long_name;
    for (int i = 0; i < 6; ++i) {
        if (i > 0)
            long_name += '.';
        long_name.append(50, 'a');
    }
    dns::QueryBuilder builder;
    builder.add_question(long_name, dns::RecordType::A);
    EXPECT_THROW({ [[maybe_unused]] auto _ = builder.build(); }, DnsPacketException);
}

TEST(QueryBuilderTest, AcceptsMaxNameLength) {
    // Build a name whose encoded form fits within the 255-octet limit.
    // Label data: 62+62+62+61 = 247 bytes; 3 dots in the string form.
    // Encoded: 247 (data) + 4 (length bytes) + 1 (terminator) = 252.
    std::string max_name;
    max_name.append(62, 'a');
    max_name += '.';
    max_name.append(62, 'a');
    max_name += '.';
    max_name.append(62, 'a');
    max_name += '.';
    max_name.append(61, 'a');
    ASSERT_EQ(max_name.size(), 250U);

    dns::QueryBuilder builder;
    builder.add_question(max_name, dns::RecordType::A);
    EXPECT_NO_THROW({ [[maybe_unused]] auto _ = builder.build(); });
}

// ===========================================================================
//  Input validation — dns::validate_query_name
// ===========================================================================

TEST(ValidateQueryNameTest, AcceptsEveryNameTheBuilderEncodes) {
    // The pre-flight check is the same grammar without a packet: root in both
    // spellings, a trailing dot and a maximal label all still encode.
    EXPECT_TRUE(dns::validate_query_name("example.com", dns::RecordType::A).has_value());
    EXPECT_TRUE(dns::validate_query_name("example.com.", dns::RecordType::AAAA).has_value());
    EXPECT_TRUE(dns::validate_query_name(".", dns::RecordType::A).has_value());
    EXPECT_TRUE(dns::validate_query_name("", dns::RecordType::A).has_value());
    EXPECT_TRUE(dns::validate_query_name(std::string(63, 'a') + ".test", dns::RecordType::A).has_value());
}

TEST(ValidateQueryNameTest, RejectsEveryNameTheBuilderThrows) {
    EXPECT_FALSE(dns::validate_query_name(std::string(64, 'a') + ".test", dns::RecordType::A).has_value());
    EXPECT_FALSE(dns::validate_query_name("a..b", dns::RecordType::A).has_value());
    EXPECT_FALSE(dns::validate_query_name(".example.com", dns::RecordType::A).has_value());
    EXPECT_FALSE(dns::validate_query_name(std::string("foo\0bar.test", 12), dns::RecordType::A).has_value());

    std::string long_name;
    for (int i = 0; i < 6; ++i) {
        if (i > 0)
            long_name += '.';
        long_name.append(50, 'a');
    }
    EXPECT_FALSE(dns::validate_query_name(long_name, dns::RecordType::A).has_value());
}

TEST(ValidateQueryNameTest, ReportsTheWireReasonInsteadOfThrowing) {
    const auto accepted = dns::validate_query_name("example.com", dns::RecordType::A);
    ASSERT_TRUE(accepted.has_value());
    const auto rejected = dns::validate_query_name("a..b", dns::RecordType::A);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_FALSE(rejected.error().reason.empty());
}

TEST(QueryBuilderTest, ThrowsOnEdnsVersionNonZero) {
    dns::QueryBuilder builder;
    builder.add_question("example.com", dns::RecordType::A);
    builder.add_edns(4096, 1, false);
    EXPECT_THROW({ [[maybe_unused]] auto _ = builder.build(); }, DnsPacketException);
}

TEST(QueryBuilderTest, ThrowsOnEdnsPayloadTooSmall) {
    dns::QueryBuilder builder;
    builder.add_question("example.com", dns::RecordType::A);
    builder.add_edns(511, 0, false);
    EXPECT_THROW({ [[maybe_unused]] auto _ = builder.build(); }, DnsPacketException);
}

TEST(QueryBuilderTest, ThrowsOnEdnsOptionsTotalTooLarge) {
    // Two options whose combined encoded size exceeds the 16-bit RDLENGTH
    // field must fail instead of silently wrapping the length.
    std::vector<dns::EdnsOption> opts = {
        {1, std::vector<std::uint8_t>(40000, 0xAA)},
        {2, std::vector<std::uint8_t>(40000, 0xBB)},
    };
    dns::QueryBuilder builder;
    builder.add_question("example.com", dns::RecordType::A);
    builder.add_edns(4096, 0, false, opts);
    EXPECT_THROW({ [[maybe_unused]] auto _ = builder.build(); }, DnsPacketException);
}

TEST(QueryBuilderTest, ThrowsOnEdnsOptionDataTooLarge) {
    std::vector<dns::EdnsOption> opts = {
        {1, std::vector<std::uint8_t>(70000, 0xAA)},
    };
    dns::QueryBuilder builder;
    builder.add_question("example.com", dns::RecordType::A);
    builder.add_edns(4096, 0, false, opts);
    EXPECT_THROW({ [[maybe_unused]] auto _ = builder.build(); }, DnsPacketException);
}

TEST(QueryBuilderTest, AcceptsEdnsPayload512) {
    dns::QueryBuilder builder;
    builder.add_question("example.com", dns::RecordType::A);
    builder.add_edns(512, 0, false);
    EXPECT_NO_THROW({ [[maybe_unused]] auto _ = builder.build(); });
}

// ===========================================================================
//  Exception message content
// ===========================================================================

TEST(QueryBuilderTest, ExceptionMessageContainsRelevantInfo) {
    dns::QueryBuilder empty;
    try {
        [[maybe_unused]] auto _ = empty.build();
        FAIL() << "Expected DnsPacketException";
    } catch (const DnsPacketException& e) {
        EXPECT_NE(std::string_view(e.what()).find("question"), std::string_view::npos);
    }
}

TEST(QueryBuilderTest, ExceptionGetName) {
    dns::QueryBuilder empty;
    try {
        [[maybe_unused]] auto _ = empty.build();
    } catch (const DnsPacketException& e) {
        EXPECT_EQ(e.get_name(), "DnsPacketException");
    }
}

// ===========================================================================
//  RCODE
// ===========================================================================

TEST(QueryBuilderTest, EmbeddedNulInQueryNameIsRejected) {
    const std::string host("foo\0bar.test", 12);
    EXPECT_THROW(
        { [[maybe_unused]] const auto wire = dns::QueryBuilder{}.add_question(host, dns::RecordType::A).build(); },
        DnsPacketException);
}

TEST(QueryBuilderTest, ExtendedRcodeIsEncodedWithoutNarrowing) {
    const auto wire = dns::QueryBuilder{}
                          .add_question("example.com", dns::RecordType::A)
                          .rcode(static_cast<dns::Rcode>(256))
                          .add_edns(1232)
                          .build();
    const auto parsed = dns::RecordParser::parse_response(wire);
    EXPECT_EQ(static_cast<std::uint16_t>(parsed.rcode), 256U);
    EXPECT_THROW(
        {
            [[maybe_unused]] const auto invalid =
                dns::QueryBuilder{}.add_question("example.com", dns::RecordType::A).rcode(dns::Rcode::BADVERS).build();
        },
        DnsPacketException);
    EXPECT_THROW(
        {
            [[maybe_unused]] const auto invalid = dns::QueryBuilder{}
                                                      .add_question("example.com", dns::RecordType::A)
                                                      .rcode(static_cast<dns::Rcode>(4096))
                                                      .add_edns(1232)
                                                      .build();
        },
        DnsPacketException);
}

TEST(QueryBuilderTest, RcodeSetsHeaderBits) {
    auto packet = dns::QueryBuilder{}
                      .id(0)
                      .rd(false)
                      .rcode(dns::Rcode::REFUSED)
                      .add_question("example.com", dns::RecordType::A)
                      .build();

    // RCODE = 5 (REFUSED) in the low 4 bits of the flags word
    EXPECT_EQ(read_u16(packet, 2), 0x0005);
}

TEST(QueryBuilderTest, RcodeNxdomain) {
    auto packet = dns::QueryBuilder{}
                      .id(0)
                      .rd(false)
                      .rcode(dns::Rcode::NXDOMAIN)
                      .add_question("example.com", dns::RecordType::A)
                      .build();

    EXPECT_EQ(read_u16(packet, 2), 0x0003);
}

// ===========================================================================
//  EDNS0 — default / empty options
// ===========================================================================

TEST(QueryBuilderTest, EdnsDefaultOptions) {
    // add_edns with no options argument uses the default std::span{}
    auto packet = dns::QueryBuilder{}.add_question("example.com", dns::RecordType::A).add_edns(4096).build();

    std::size_t opt_offset = 29;
    // RDLENGTH should be 0 (no options)
    EXPECT_EQ(read_u16(packet, opt_offset + 9), 0);
}

TEST(QueryBuilderTest, EdnsEmptyExplicitOptions) {
    std::vector<dns::EdnsOption> empty_opts;
    auto packet = dns::QueryBuilder{}
                      .add_question("example.com", dns::RecordType::A)
                      .add_edns(4096, 0, false, empty_opts)
                      .build();

    std::size_t opt_offset = 29;
    EXPECT_EQ(read_u16(packet, opt_offset + 9), 0);
}
