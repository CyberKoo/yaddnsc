#ifndef YADDNSC_INFRASTRUCTURE_DNS_CODEC_BUILDER_H
#define YADDNSC_INFRASTRUCTURE_DNS_CODEC_BUILDER_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/codec/types.h"

namespace dns {

/// A query name the wire layer refuses to encode, with the wire-format reason.
struct QueryNameError {
    std::string reason;
};

/// Check one domain name against the wire grammar without building a packet.
///
/// Applies exactly the name rules QueryBuilder::build() applies (RFC 1035
/// §4.1.2: no embedded NUL, labels of 1..63 octets, at most 255 encoded
/// octets), so a caller can reject a local question without allocating a
/// packet or acquiring entropy for a transaction ID.
///
/// @param host  Question name; "" and "." both denote the root.
/// @return The rejection reason, or nothing when the name is encodable.
///         Allocation failure may propagate.
[[nodiscard]] std::expected<void, QueryNameError> validate_query_name(std::string_view host);

/// Fluent DNS packet builder (wire format, RFC 1035).
///
/// Constructs arbitrary DNS query/update packets with full control over
/// header flags, multiple questions, optional EDNS0 (RFC 6891), and optional
/// RFC 7830 / RFC 8467 block padding computed directly from serialized bytes.
///
/// Prefer `with_random_id()` for ordinary unicast queries so cryptographic
/// entropy failures return an explicit error value instead of throwing.
/// Use `QueryBuilder{id}` when the protocol prescribes an explicit ID (e.g.
/// 0 for DoH, DoQ, or mDNS).
class QueryBuilder {
public:
    /// Construct with a cryptographically random transaction ID (OpenSSL RAND_bytes).
    /// Returns CONNECTION on entropy source failure instead of throwing or
    /// falling back to a predictable ID.
    [[nodiscard]] static std::expected<QueryBuilder, domain::DnsErrorInfo> with_random_id();

    /// Construct with an explicit ID without acquiring entropy.
    explicit QueryBuilder(std::uint16_t id) noexcept;

    // ── Header flags ──────────────────────────────────────────────

    /// Set the 16-bit transaction ID.
    QueryBuilder& id(std::uint16_t id) noexcept;

    /// QR — 0 = query, 1 = response.
    QueryBuilder& qr(bool v) noexcept;

    /// OPCODE — 0 = standard query, 1 = inverse, 2 = server status, etc.
    QueryBuilder& opcode(std::uint8_t v) noexcept;

    /// AA — Authoritative Answer.
    QueryBuilder& aa(bool v) noexcept;

    /// TC — TrunCation.
    QueryBuilder& tc(bool v) noexcept;

    /// RD — Recursion Desired.
    QueryBuilder& rd(bool v) noexcept;

    /// RA — Recursion Available.
    QueryBuilder& ra(bool v) noexcept;

    /// RCODE — response code (default: NOERROR).
    QueryBuilder& rcode(Rcode v) noexcept;

    // ── Question section ──────────────────────────────────────────

    /// Append a question to the question section with a typed RecordClass.
    QueryBuilder& add_question(std::string_view qname, RecordType qtype, RecordClass qclass = RecordClass::IN);

    /// Append a question with a raw 16-bit QCLASS value (e.g. mDNS QU bit).
    QueryBuilder& add_question_raw_qclass(std::string_view qname, RecordType qtype, std::uint16_t raw_qclass);

    // ── EDNS0 (RFC 6891) & Padding (RFC 7830 / RFC 8467) ─────────

    /// Attach an EDNS0 OPT pseudo-record to the additional section.
    QueryBuilder& add_edns(std::uint16_t udp_payload_size, std::uint8_t version = 0, bool dnssec_ok = false,
                           std::span<const EdnsOption> options = {});

    /// Pad the serialized message to a multiple of @p block_size octets using
    /// the EDNS(0) Padding option (option code 12, RFC 7830 / RFC 8467 §4.1).
    /// If EDNS0 has not been attached yet, build() attaches a default OPT
    /// record (512-octet payload size, version 0, DO=false).
    /// Setting @p block_size to 0 disables padding.
    QueryBuilder& pad_to_block(std::size_t block_size) noexcept;

    // ── Build ─────────────────────────────────────────────────────

    /// Produce the wire-format DNS packet.
    ///
    /// Returns INVALID_QUERY if any input violates DNS protocol constraints
    /// (empty question section, label > 63 octets, name > 255 octets,
    /// EDNS version != 0, UDP payload size < 512, or oversized EDNS options).
    [[nodiscard]] std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> build() const;

private:
    struct EdnsConfig {
        std::uint16_t udp_payload_size{512};
        std::uint8_t version{0};
        bool dnssec_ok{false};
        std::vector<EdnsOption> options{};
    };

    struct PendingQuestion {
        std::string qname;
        RecordType qtype;
        std::uint16_t qclass;  // raw 16-bit class value (allows QU bit, etc.)
    };

    std::uint16_t id_;
    bool qr_;
    std::uint8_t opcode_;
    bool aa_;
    bool tc_;
    bool rd_;
    bool ra_;
    Rcode rcode_{Rcode::NOERROR};

    std::vector<PendingQuestion> questions_;
    std::optional<EdnsConfig> edns_;
    std::size_t pad_block_size_{0};
};
}  // namespace dns

#endif  // YADDNSC_INFRASTRUCTURE_DNS_CODEC_BUILDER_H
