//
// Unit tests for infrastructure/dns/codec/builder.h — DNS query packet construction.
//
// Tests:
//   - mkquery constructs a valid RFC 1035 query packet.
//   - mkquery dispatch with fallback returns a non-empty packet.
//   - QueryBuilder for custom query construction.
// =============================================================================

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "infrastructure/dns/codec/builder.h"
#include "infrastructure/dns/codec/query_util.hpp"
#include "infrastructure/dns/codec/types.h"

// ===========================================================================
// Helper: verify the DNS header of any query packet (12 bytes).
// ===========================================================================

namespace {

/// Verify the DNS header structure for a standard query (mkquery).
///
/// Verifies all fixed header fields. The TXID is random and may be any
/// 16-bit value (including 0x0000), so it is not asserted here.
/// Randomness is validated in TxidRandomness below.
void expect_standard_query_header(const std::vector<std::uint8_t>& packet) {
    ASSERT_GE(packet.size(), 12U) << "Packet must have at least a 12-byte header";

    // Flags: bytes 2-3 = 0x0100 (standard query, RD=1)
    EXPECT_EQ(packet[2], 0x01) << "Flags high byte: standard query with RD";
    EXPECT_EQ(packet[3], 0x00) << "Flags low byte";

    // QDCOUNT = 1 (bytes 4-5)
    EXPECT_EQ(packet[4], 0x00);
    EXPECT_EQ(packet[5], 0x01);

    // ANCOUNT = 0 (bytes 6-7)
    EXPECT_EQ(packet[6], 0x00);
    EXPECT_EQ(packet[7], 0x00);

    // NSCOUNT = 0 (bytes 8-9)
    EXPECT_EQ(packet[8], 0x00);
    EXPECT_EQ(packet[9], 0x00);

    // ARCOUNT = 1 (bytes 10-11) — EDNS0 OPT pseudo-record is appended.
    EXPECT_EQ(packet[10], 0x00);
    EXPECT_EQ(packet[11], 0x01);
}

/// Verify that the QNAME at offset 12 encodes "example.com" correctly.
void expect_qname_example_com(const std::vector<std::uint8_t>& packet, std::size_t offset = 12) {
    // \x07example\x03com\x00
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
    EXPECT_EQ(packet[offset + 12], 0);  // root label
}

/// Compute QNAME length from the encoded form (sum of label lengths + labels + root).
size_t encoded_qname_length(const std::vector<std::uint8_t>& packet, std::size_t offset = 12) {
    std::size_t len = 0;
    while (offset + len < packet.size()) {
        auto label_len = packet[offset + len];
        ++len;  // length byte
        if (label_len == 0)
            break;  // root label
        len += label_len;
    }
    return len;
}

}  // anonymous namespace

// ===========================================================================
// build_query — standard DNS query
// ===========================================================================

TEST(BuildQueryTest, BuildsExampleCom_A) {
    auto packet = dns::build_query("example.com", dns::RecordType::A).value();

    expect_standard_query_header(packet);
    expect_qname_example_com(packet, 12);

    // QTYPE (after QNAME end): ns_t_a = 1 → 0x0001
    std::size_t qname_len = encoded_qname_length(packet, 12);
    std::size_t qtype_offset = 12 + qname_len;
    ASSERT_GE(packet.size(), qtype_offset + 4);
    EXPECT_EQ(packet[qtype_offset], 0x00);
    EXPECT_EQ(packet[qtype_offset + 1], 0x01);  // A record

    // QCLASS = IN (1) → 0x0001
    EXPECT_EQ(packet[qtype_offset + 2], 0x00);
    EXPECT_EQ(packet[qtype_offset + 3], 0x01);
}

TEST(BuildQueryTest, BuildsGoogleCom_AAAA) {
    auto packet = dns::build_query("google.com", dns::RecordType::AAAA).value();

    expect_standard_query_header(packet);

    // QNAME: \x06google\x03com\x00
    ASSERT_GE(packet.size(), 12 + 11);
    EXPECT_EQ(packet[12], 6);
    EXPECT_EQ(packet[13], 'g');
    EXPECT_EQ(packet[14], 'o');
    EXPECT_EQ(packet[15], 'o');
    EXPECT_EQ(packet[16], 'g');
    EXPECT_EQ(packet[17], 'l');
    EXPECT_EQ(packet[18], 'e');
    EXPECT_EQ(packet[19], 3);
    EXPECT_EQ(packet[20], 'c');
    EXPECT_EQ(packet[21], 'o');
    EXPECT_EQ(packet[22], 'm');
    EXPECT_EQ(packet[23], 0);

    // QTYPE = AAAA (28) → 0x001C
    EXPECT_EQ(packet[24], 0x00);
    EXPECT_EQ(packet[25], 0x1C);

    // QCLASS = IN (1)
    EXPECT_EQ(packet[26], 0x00);
    EXPECT_EQ(packet[27], 0x01);
}

TEST(BuildQueryTest, TotalPacketSize) {
    auto packet = dns::build_query("example.com", dns::RecordType::A).value();
    // header(12) + QNAME(\x07example\x03com\x00 = 13) + QTYPE(2) + QCLASS(2)
    //   = 29, plus EDNS0 OPT pseudo-record (root name 1 + type 2 + class 2
    //   + TTL 4 + rdlength 2 + rdata 0 = 11) = 40.
    EXPECT_EQ(packet.size(), 40U);
}

TEST(BuildQueryTest, BuildsDeepSubdomain) {
    auto packet = dns::build_query("a.b.c.example.com", dns::RecordType::A).value();

    expect_standard_query_header(packet);

    // QNAME: \x01a\x01b\x01c\x07example\x03com\x00
    ASSERT_GE(packet.size(), 12 + 17 + 4);
    EXPECT_EQ(packet[12], 1);
    EXPECT_EQ(packet[13], 'a');
    EXPECT_EQ(packet[14], 1);
    EXPECT_EQ(packet[15], 'b');
    EXPECT_EQ(packet[16], 1);
    EXPECT_EQ(packet[17], 'c');
    EXPECT_EQ(packet[18], 7);
    EXPECT_EQ(packet[19], 'e');
    EXPECT_EQ(packet[20], 'x');
    EXPECT_EQ(packet[21], 'a');
    EXPECT_EQ(packet[22], 'm');
    EXPECT_EQ(packet[23], 'p');
    EXPECT_EQ(packet[24], 'l');
    EXPECT_EQ(packet[25], 'e');
    EXPECT_EQ(packet[26], 3);
    EXPECT_EQ(packet[27], 'c');
    EXPECT_EQ(packet[28], 'o');
    EXPECT_EQ(packet[29], 'm');
    EXPECT_EQ(packet[30], 0);

    // QTYPE = A
    EXPECT_EQ(packet[31], 0x00);
    EXPECT_EQ(packet[32], 0x01);
    // QCLASS = IN
    EXPECT_EQ(packet[33], 0x00);
    EXPECT_EQ(packet[34], 0x01);
}

TEST(BuildQueryTest, TxidRandomness) {
    // TXID must be random — two consecutive calls should produce different IDs.
    // The probability of colliding is 1/65536 per pair, negligible for 1 trial.
    auto packet1 = dns::build_query("example.com", dns::RecordType::A).value();
    auto packet2 = dns::build_query("google.com", dns::RecordType::AAAA).value();

    ASSERT_GE(packet1.size(), 2U);
    ASSERT_GE(packet2.size(), 2U);

    auto txid1 = (static_cast<std::uint16_t>(packet1[0]) << 8) | packet1[1];
    auto txid2 = (static_cast<std::uint16_t>(packet2[0]) << 8) | packet2[1];

    EXPECT_NE(txid1, txid2) << "Consecutive mkquery() calls must produce different TXIDs";
}

// ===========================================================================
// build_query — dispatch
// ===========================================================================

TEST(BuildQueryTest, ReturnsNonEmpty) {
    auto packet = dns::build_query("example.com", dns::RecordType::A).value();
    EXPECT_GT(packet.size(), 12U);
}

// ===========================================================================
// QueryBuilder — direct construction
// ===========================================================================

TEST(QueryBuilderTest, WithoutEdns_HasNoAdditionalSection) {
    auto packet =
        dns::QueryBuilder::with_random_id().value().add_question("example.com", dns::RecordType::A).build().value();

    ASSERT_GE(packet.size(), 12U);
    EXPECT_EQ(packet[2], 0x01);  // standard query, RD=1
    EXPECT_EQ(packet[3], 0x00);

    // QDCOUNT = 1
    EXPECT_EQ(packet[4], 0x00);
    EXPECT_EQ(packet[5], 0x01);

    // ARCOUNT = 0 (no EDNS0)
    EXPECT_EQ(packet[10], 0x00);
    EXPECT_EQ(packet[11], 0x00);

    // Bare question section: 12 + 13 + 4 = 29 bytes
    EXPECT_EQ(packet.size(), 29U);
}

TEST(QueryBuilderTest, WithEdns_HasAdditionalSection) {
    auto packet = dns::QueryBuilder::with_random_id()
                      .value()
                      .add_question("example.com", dns::RecordType::A)
                      .add_edns(4096)
                      .build()
                      .value();

    expect_standard_query_header(packet);  // ARCOUNT = 1 implies EDNS0
    EXPECT_EQ(packet.size(), 40U);
}
