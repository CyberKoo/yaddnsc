#include "builder.h"

#include <cstddef>
#include <expected>
#include <string>
#include <utility>

#include <yaddnsc/util/format.hpp>

#include "domain/error/dns_error.h"
#include "infrastructure/crypto/random.hpp"
#include "support/fmt.hpp"

namespace dns {
namespace {

// Bit positions in the 16-bit DNS flags field (RFC 1035 §4.1.1).
constexpr std::uint16_t FLAG_QR = 0x8000;  // bit 15
constexpr std::uint16_t FLAG_AA = 0x0400;  // bit 10
constexpr std::uint16_t FLAG_TC = 0x0200;  // bit 9
constexpr std::uint16_t FLAG_RD = 0x0100;  // bit 8
constexpr std::uint16_t FLAG_RA = 0x0080;  // bit 7

// EDNS0 OPT record constants (RFC 6891, RFC 7830).
constexpr std::uint16_t OPT_RR_TYPE = 41;
constexpr std::uint16_t EDNS_OPTION_PADDING = 12;
constexpr std::size_t OPT_FIXED_SIZE = 11;  // root(1) + type(2) + class(2) + ttl(4) + rdlength(2)
constexpr std::size_t EDNS_OPTION_HEADER_SIZE = 4;

[[nodiscard]] std::unexpected<domain::DnsErrorInfo> invalid_query(std::string message) {
    return std::unexpected(domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, std::move(message)});
}

/// Validate a domain name against RFC 1035 §4.1.2 label and total wire-length
/// rules, invoking @p on_label for each validated label in a single pass.
template<typename OnLabel>
[[nodiscard]] std::expected<void, std::string> scan_domain_name(const std::string_view name, OnLabel&& on_label) {
    if (name.contains('\0')) {
        return std::unexpected(std::string("DNS query name contains an embedded NUL"));
    }
    if (name.empty() || name == ".") {
        return {};
    }
    const bool trailing_dot = name.back() == '.';
    const std::size_t encoded_size = name.size() + (trailing_dot ? 1 : 2);
    if (encoded_size > 255) {
        return std::unexpected(fmt::format("Domain name \"{}\" is too long ({} octets, max 255)", name, encoded_size));
    }
    std::size_t pos = 0;
    while (pos < name.size()) {
        auto dot = name.find('.', pos);
        if (dot == std::string_view::npos) {
            dot = name.size();
        }
        const std::size_t label_len = dot - pos;
        if (label_len == 0) {
            return std::unexpected(fmt::format("Empty label in domain name \"{}\" at offset {}", name, pos));
        }
        if (label_len > 63) {
            return std::unexpected(fmt::format("Label too long in domain name \"{}\" at offset {}", name, pos));
        }
        on_label(name.substr(pos, label_len));
        pos = dot + 1;
    }
    return {};
}

class WireWriter {
public:
    WireWriter() { buf_.reserve(512); }

    [[nodiscard]] std::size_t size() const noexcept { return buf_.size(); }

    void write_uint16(std::uint16_t v) {
        buf_.push_back(static_cast<std::uint8_t>(v >> 8));
        buf_.push_back(static_cast<std::uint8_t>(v & 0xFF));
    }

    void write_uint32(std::uint32_t v) {
        buf_.push_back(static_cast<std::uint8_t>(v >> 24));
        buf_.push_back(static_cast<std::uint8_t>(v >> 16));
        buf_.push_back(static_cast<std::uint8_t>(v >> 8));
        buf_.push_back(static_cast<std::uint8_t>(v & 0xFF));
    }

    void write_zeros(const std::size_t count) { buf_.insert(buf_.end(), count, 0); }

    // Validate and encode a domain name into DNS label sequence (RFC 1035 §4.1.2)
    // in a single pass.
    [[nodiscard]] std::expected<void, std::string> try_encode_name(const std::string_view name) {
        const std::size_t checkpoint = buf_.size();
        auto scanned = scan_domain_name(name, [this](const std::string_view label) {
            buf_.push_back(static_cast<std::uint8_t>(label.size()));
            for (const char ch : label) {
                buf_.push_back(static_cast<std::uint8_t>(ch));
            }
        });
        if (!scanned) {
            buf_.resize(checkpoint);
            return scanned;
        }
        buf_.push_back(0);  // Root label (terminator).
        return {};
    }

    void write_bytes(std::span<const std::uint8_t> bytes) { buf_.insert(buf_.end(), bytes.begin(), bytes.end()); }

    [[nodiscard]] std::vector<std::uint8_t> finish() && { return std::move(buf_); }

private:
    std::vector<std::uint8_t> buf_;
};

[[nodiscard]] std::uint16_t build_flags(bool qr, std::uint8_t opcode, bool aa, bool tc, bool rd, bool ra,
                                        std::uint16_t rcode) noexcept {
    return static_cast<std::uint16_t>((qr ? FLAG_QR : 0) | (static_cast<std::uint16_t>(opcode & 0x0F) << 11) |
                                      (aa ? FLAG_AA : 0) | (tc ? FLAG_TC : 0) | (rd ? FLAG_RD : 0) |
                                      (ra ? FLAG_RA : 0) | (rcode & 0x0F));
}

/// Serialize the additional section's EDNS0 OPT pseudo-record (RFC 6891),
/// optionally appending an RFC 7830 padding option sized directly from the
/// writer's actual byte offset so the final packet aligns to @p pad_block_size.
[[nodiscard]] std::expected<void, domain::DnsErrorInfo> build_edns_opt(WireWriter& w, std::uint16_t udp_payload_size,
                                                                       std::uint8_t version, bool dnssec_ok,
                                                                       std::span<const EdnsOption> options,
                                                                       std::uint16_t rcode,
                                                                       std::size_t pad_block_size) {
    // RFC 6891 §4: EDNS version MUST be 0.
    if (version != 0) {
        return invalid_query(
            fmt::format("EDNS version {} is not supported (only version 0 is valid)", static_cast<unsigned>(version)));
    }

    // RFC 6891 §6.1: UDP payload size MUST be ≥ 512.
    if (udp_payload_size < 512) {
        return invalid_query(fmt::format("EDNS UDP payload size {} is too small (minimum 512)", udp_payload_size));
    }

    // Compute total option data size in a wide type before writing OPT header.
    std::size_t rdlength = 0;
    for (const auto& opt : options) {
        if (opt.data.size() > 0xFFFF) {
            return invalid_query(
                fmt::format("EDNS option {} data is too large ({} octets, max 65535)", opt.code, opt.data.size()));
        }
        rdlength += EDNS_OPTION_HEADER_SIZE + opt.data.size();
    }

    std::optional<std::size_t> pad_length;
    if (pad_block_size > 0) {
        const std::size_t unpadded_size = w.size() + OPT_FIXED_SIZE + rdlength + EDNS_OPTION_HEADER_SIZE;
        const std::size_t remainder = unpadded_size % pad_block_size;
        const std::size_t pad = remainder == 0 ? 0 : pad_block_size - remainder;
        pad_length = pad;
        rdlength += EDNS_OPTION_HEADER_SIZE + pad;
    }

    if (rdlength > 0xFFFF) {
        return invalid_query(fmt::format("EDNS options are too large ({} octets, max 65535)", rdlength));
    }

    // Name: root (single zero byte).
    if (auto encoded = w.try_encode_name(""); !encoded) {
        return invalid_query(std::move(encoded.error()));
    }

    // Type: OPT (41).
    w.write_uint16(OPT_RR_TYPE);

    // Class: sender's UDP payload size.
    w.write_uint16(udp_payload_size);

    // TTL: extended RCODE | version | DO bit | Z
    const auto ttl = static_cast<std::uint32_t>((static_cast<std::uint32_t>(rcode >> 4) << 24) |
                                                (static_cast<std::uint32_t>(version) << 16) |
                                                (dnssec_ok ? std::uint32_t{0x8000} : std::uint32_t{0}));
    w.write_uint32(ttl);

    w.write_uint16(static_cast<std::uint16_t>(rdlength));

    // Write each explicit option: code(2) + length(2) + data.
    for (const auto& opt : options) {
        w.write_uint16(opt.code);
        w.write_uint16(static_cast<std::uint16_t>(opt.data.size()));
        w.write_bytes(opt.data);
    }

    // Write RFC 7830 padding option if requested.
    if (pad_length.has_value()) {
        w.write_uint16(EDNS_OPTION_PADDING);
        w.write_uint16(static_cast<std::uint16_t>(*pad_length));
        w.write_zeros(*pad_length);
    }
    return {};
}
}  // anonymous namespace

// ===========================================================================
//  QueryBuilder  —  public fluent builder
// ===========================================================================

std::expected<QueryBuilder, domain::DnsErrorInfo> QueryBuilder::with_random_id() {
    auto id = crypto::random_u16();
    if (!id) {
        return std::unexpected(domain::DnsErrorInfo{domain::DnsError::CONNECTION, id.error().what()});
    }
    return QueryBuilder{*id};
}

QueryBuilder::QueryBuilder(const std::uint16_t id) noexcept
    : id_(id), qr_(false), opcode_(0), aa_(false), tc_(false), rd_(true), ra_(false) {}

QueryBuilder& QueryBuilder::id(std::uint16_t id) noexcept {
    id_ = id;
    return *this;
}

QueryBuilder& QueryBuilder::qr(bool v) noexcept {
    qr_ = v;
    return *this;
}

QueryBuilder& QueryBuilder::opcode(std::uint8_t v) noexcept {
    opcode_ = v;
    return *this;
}

QueryBuilder& QueryBuilder::aa(bool v) noexcept {
    aa_ = v;
    return *this;
}

QueryBuilder& QueryBuilder::tc(bool v) noexcept {
    tc_ = v;
    return *this;
}

QueryBuilder& QueryBuilder::rd(bool v) noexcept {
    rd_ = v;
    return *this;
}

QueryBuilder& QueryBuilder::ra(bool v) noexcept {
    ra_ = v;
    return *this;
}

QueryBuilder& QueryBuilder::rcode(Rcode v) noexcept {
    rcode_ = v;
    return *this;
}

QueryBuilder& QueryBuilder::add_question(std::string_view qname, RecordType qtype, RecordClass qclass) {
    questions_.push_back(PendingQuestion{
        .qname = std::string(qname),
        .qtype = qtype,
        .qclass = std::to_underlying(qclass),
    });
    return *this;
}

QueryBuilder& QueryBuilder::add_question_raw_qclass(std::string_view qname, RecordType qtype,
                                                    std::uint16_t raw_qclass) {
    questions_.push_back(PendingQuestion{
        .qname = std::string(qname),
        .qtype = qtype,
        .qclass = raw_qclass,
    });
    return *this;
}

QueryBuilder& QueryBuilder::add_edns(std::uint16_t udp_payload_size, std::uint8_t version, bool dnssec_ok,
                                     std::span<const EdnsOption> options) {
    edns_ = EdnsConfig{
        .udp_payload_size = udp_payload_size,
        .version = version,
        .dnssec_ok = dnssec_ok,
        .options = std::vector(options.begin(), options.end()),
    };
    return *this;
}

QueryBuilder& QueryBuilder::pad_to_block(const std::size_t block_size) noexcept {
    pad_block_size_ = block_size;
    return *this;
}

std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> QueryBuilder::build() const {
    if (questions_.empty()) {
        return invalid_query("Query must have at least one question");
    }

    const bool emit_edns = edns_.has_value() || pad_block_size_ > 0;
    if (std::to_underlying(rcode_) > 0x0fff || (std::to_underlying(rcode_) > 15 && !emit_edns)) {
        return invalid_query("Extended DNS RCODE requires EDNS and must fit 12 bits");
    }
    if (questions_.size() > 0xffff) {
        return invalid_query("Too many DNS questions");
    }
    WireWriter w;

    const auto qdcount = static_cast<std::uint16_t>(questions_.size());
    const auto arcount = emit_edns ? static_cast<std::uint16_t>(1) : std::uint16_t{0};

    // ---- Header (12 bytes) ----
    w.write_uint16(id_);
    w.write_uint16(build_flags(qr_, opcode_, aa_, tc_, rd_, ra_, std::to_underlying(rcode_)));
    w.write_uint16(qdcount);
    w.write_uint16(0);  // ANCOUNT
    w.write_uint16(0);  // NSCOUNT
    w.write_uint16(arcount);

    // ---- Question section ----
    for (const auto& q : questions_) {
        if (auto encoded = w.try_encode_name(q.qname); !encoded) {
            return invalid_query(std::move(encoded.error()));
        }
        w.write_uint16(std::to_underlying(q.qtype));
        w.write_uint16(q.qclass);  // raw 16-bit value (QU bit may be set)
    }

    // ---- Additional section: EDNS0 OPT pseudo-record ----
    if (emit_edns) {
        const EdnsConfig default_edns{};
        const auto& edns = edns_.has_value() ? *edns_ : default_edns;
        if (auto built = build_edns_opt(w, edns.udp_payload_size, edns.version, edns.dnssec_ok, edns.options,
                                        std::to_underlying(rcode_), pad_block_size_);
            !built) {
            return std::unexpected(std::move(built.error()));
        }
    }

    return std::move(w).finish();
}

std::expected<void, QueryNameError> validate_query_name(const std::string_view host) {
    return scan_domain_name(host, [](std::string_view) {}).transform_error([](std::string reason) {
        return QueryNameError{std::move(reason)};
    });
}
}  // namespace dns
