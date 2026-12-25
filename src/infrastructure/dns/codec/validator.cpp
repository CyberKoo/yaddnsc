#include "validator.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <yaddnsc/util/format.hpp>

#include "domain/error/dns_error.h"
#include "infrastructure/dns/codec/dns_lookup_exception.h"
#include "infrastructure/dns/codec/framing.hpp"
#include "infrastructure/dns/codec/types.h"
#include "infrastructure/dns/codec/wire_name.h"
#include "support/bytes.hpp"
#include "support/fmt.hpp"

namespace dns::Validator {
namespace {

/// The in-answer CNAME chain (RFC 1034 §3.6.2) walked from the queried owner
/// to the final endpoint.
class CnameChain {
public:
    explicit CnameChain(std::string owner) : chain_{std::move(owner)} {}

    [[nodiscard]] std::expected<void, domain::DnsErrorInfo> advance(const ParsedMessage& message,
                                                                    const std::span<const std::uint8_t> wire) {
        for (;;) {
            std::optional<std::string> target;
            for (const auto& rr : message.answers) {
                if (rr.qclass != static_cast<std::uint16_t>(RecordClass::IN) ||
                    rr.type != static_cast<std::uint16_t>(RecordType::CNAME) || !name_matches(rr.name, chain_.back())) {
                    continue;
                }
                size_t end = rr.rdata_offset;
                std::string next;
                try {
                    next = decompress_name(wire, end);
                } catch (const DnsLookupException& error) {
                    return std::unexpected(domain::DnsErrorInfo{error.get_error(), error.what()});
                }
                if (end != rr.rdata_offset + rr.rdata_length || (target && !name_matches(*target, next))) {
                    return std::unexpected(
                        domain::DnsErrorInfo{domain::DnsError::PARSE, "Invalid or conflicting CNAME RDATA"});
                }
                target = std::move(next);
            }
            if (!target) {
                return {};
            }
            if (chain_.size() > 16) {
                return std::unexpected(
                    domain::DnsErrorInfo{domain::DnsError::PARSE, "DNS CNAME chain exceeds 16 hops"});
            }
            if (std::ranges::any_of(chain_, [&target](const auto& name) { return name_matches(name, *target); })) {
                return std::unexpected(
                    domain::DnsErrorInfo{domain::DnsError::PARSE, "DNS CNAME chain contains a cycle"});
            }
            chain_.push_back(std::move(*target));
        }
    }

    [[nodiscard]] const std::vector<std::string>& chain() const noexcept { return chain_; }

private:
    std::vector<std::string> chain_;
};

}  // namespace

std::expected<Question, domain::DnsErrorInfo> parse_request(const std::span<const std::uint8_t> request) {
    if (request.size() < HEADER_SIZE || (request[2] & 0x80) != 0 ||
        Utils::Bytes::read_u16_be(request.subspan(4)) != 1) {
        return std::unexpected(domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY,
                                                    "DNS request has an invalid header or question count"});
    }
    try {
        return decode_first_question(request);
    } catch (const DnsLookupException& error) {
        return std::unexpected(domain::DnsErrorInfo{domain::DnsError::INVALID_QUERY, error.what()});
    }
}

std::expected<void, domain::DnsErrorInfo> validate_query(const std::span<const std::uint8_t> request) {
    auto asked = parse_request(request);
    if (!asked) {
        return std::unexpected(std::move(asked.error()));
    }
    return {};
}

std::expected<bool, domain::DnsErrorInfo> match_response(const std::span<const std::uint8_t> request,
                                                         const std::span<const std::uint8_t> response) {
    auto asked = parse_request(request);
    if (!asked) {
        return std::unexpected(std::move(asked.error()));
    }
    return match_response(request, *asked, response);
}

std::expected<bool, domain::DnsErrorInfo> match_response(const std::span<const std::uint8_t> request,
                                                         const Question& asked,
                                                         const std::span<const std::uint8_t> response) {
    if (response.size() < 2 || response[0] != request[0] || response[1] != request[1]) {
        return false;
    }
    if (response.size() < HEADER_SIZE) {
        return std::unexpected(domain::DnsErrorInfo{domain::DnsError::PARSE, "DNS response too short"});
    }
    if ((response[2] & 0x78) != (request[2] & 0x78)) {
        return false;
    }
    if ((response[2] & 0x80) == 0) {
        return std::unexpected(domain::DnsErrorInfo{domain::DnsError::PARSE, "DNS response has QR=0 (not a response)"});
    }
    const auto count = Utils::Bytes::read_u16_be(response.subspan(4));
    if (count == 0 && (response[3] & 0x0f) != 0) {
        return true;
    }
    if (count != 1) {
        return std::unexpected(domain::DnsErrorInfo{domain::DnsError::PARSE, "DNS response QDCOUNT must be 1"});
    }
    try {
        const auto answered = decode_first_question(response);
        return name_matches(asked.qname, answered.qname) && asked.qtype == answered.qtype &&
               asked.qclass == answered.qclass;
    } catch (const DnsLookupException& error) {
        return std::unexpected(domain::DnsErrorInfo{
            domain::DnsError::PARSE, std::string("DNS response has malformed question section: ") + error.what()});
    }
}

std::expected<void, domain::DnsErrorInfo> validate_response(const std::span<const std::uint8_t> request,
                                                            const std::span<const std::uint8_t> response) {
    auto matched = match_response(request, response);
    if (!matched) {
        return std::unexpected(std::move(matched.error()));
    }
    if (!*matched) {
        return std::unexpected(
            domain::DnsErrorInfo{domain::DnsError::PARSE,
                                 "DNS response transaction ID, opcode or question section does not match the query"});
    }
    return {};
}

std::expected<void, domain::DnsErrorInfo> validate_complete_response(const std::span<const std::uint8_t> query,
                                                                     const std::span<const std::uint8_t> response,
                                                                     const std::string_view transport) {
    if (auto valid = validate_response(query, response); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    if (dns::detail::is_truncated(response)) {
        return std::unexpected(domain::DnsErrorInfo{domain::DnsError::PARSE,
                                                    fmt::format("{} returned a truncated (TC) answer", transport)});
    }
    return {};
}

std::expected<void, domain::DnsErrorInfo> select_answers(ParsedMessage& message,
                                                         const std::span<const std::uint8_t> wire,
                                                         const std::string& host,
                                                         const std::optional<RecordType> type_filter) {
    if (host.empty()) {
        return {};
    }
    CnameChain cname{present_name(host)};
    if (auto advanced = cname.advance(message, wire); !advanced) {
        return advanced;
    }
    const auto& chain = cname.chain();
    if (type_filter && std::ranges::none_of(message.answers, [&chain, type_filter](const auto& rr) {
            return rr.qclass == static_cast<std::uint16_t>(RecordClass::IN) &&
                   rr.type == static_cast<std::uint16_t>(*type_filter) && name_matches(rr.name, chain.back());
        })) {
        const auto has_authority = [&message](RecordType type) {
            return std::ranges::any_of(message.authorities, [type](const auto& rr) {
                return rr.qclass == static_cast<std::uint16_t>(RecordClass::IN) &&
                       rr.type == static_cast<std::uint16_t>(type);
            });
        };
        if ((chain.size() > 1 || has_authority(RecordType::NS)) && !has_authority(RecordType::SOA)) {
            return std::unexpected(domain::DnsErrorInfo{
                domain::DnsError::PARSE, "DNS response is CNAME-only or a referral, not a complete answer"});
        }
    }
    std::erase_if(message.answers, [&chain](const auto& rr) {
        if (rr.qclass != static_cast<std::uint16_t>(RecordClass::IN)) {
            return true;
        }
        if (rr.type == static_cast<std::uint16_t>(RecordType::CNAME)) {
            return !std::ranges::any_of(chain, [&rr](const auto& name) { return name_matches(rr.name, name); });
        }
        return !name_matches(rr.name, chain.back());
    });
    return {};
}

}  // namespace dns::Validator
