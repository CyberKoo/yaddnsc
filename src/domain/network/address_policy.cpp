#include "address_policy.h"

#include <initializer_list>
#include <optional>
#include <span>

#include "domain/dns/record_kind.h"
#include "domain/network/address_family.h"

namespace domain {

namespace {

[[nodiscard]] bool is_eligible(const AddressCandidate& candidate, const RecordKind record_type,
                               const AddressPolicy& policy) noexcept {
    if (record_type == RecordKind::A) {
        return candidate.address.get_family() == AddressFamily::IPV4;
    }
    if (record_type == RecordKind::AAAA) {
        if (candidate.address.get_family() != AddressFamily::IPV6) {
            return false;
        }
        if (candidate.flags.tentative || candidate.flags.dad_failed || candidate.flags.deprecated) {
            return false;
        }
        if (!policy.allow_local_link && candidate.address.is_link_local()) {
            return false;
        }
        if (!policy.allow_ula && candidate.address.is_ula()) {
            return false;
        }
        return true;
    }
    return true;
}

}  // namespace

std::optional<InetAddress> select_address(const std::span<const AddressCandidate> candidates,
                                          const RecordKind record_type, const AddressPolicy& policy) noexcept {
    std::optional<InetAddress> fallback_temporary;
    for (const auto& candidate : candidates) {
        if (!is_eligible(candidate, record_type, policy)) {
            continue;
        }
        if (record_type == RecordKind::AAAA && candidate.flags.temporary) {
            if (!fallback_temporary) {
                fallback_temporary = candidate.address;
            }
            continue;
        }
        return candidate.address;
    }
    return fallback_temporary;
}

std::optional<InetAddress> select_address(const std::span<const InetAddress> candidates, const RecordKind record_type,
                                          const AddressPolicy& policy) noexcept {
    for (const auto& address : candidates) {
        const AddressCandidate wrapped{.address = address};
        if (is_eligible(wrapped, record_type, policy)) {
            return address;
        }
    }
    return std::nullopt;
}

std::optional<InetAddress> select_address(const std::initializer_list<InetAddress> candidates,
                                          const RecordKind record_type, const AddressPolicy& policy) noexcept {
    return select_address(std::span<const InetAddress>{candidates.begin(), candidates.size()}, record_type, policy);
}

}  // namespace domain
