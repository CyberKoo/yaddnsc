#include "address_policy.h"

#include <optional>
#include <utility>
#include <vector>

#include "domain/dns/record_kind.h"
#include "domain/network/address_family.h"

namespace domain {

std::optional<InetAddress> select_address(std::vector<AddressCandidate> candidates, RecordKind record_type,
                                          const AddressPolicy& policy) {
    if (record_type == RecordKind::A || record_type == RecordKind::AAAA) {
        const auto family = record_type == RecordKind::A ? AddressFamily::IPV4 : AddressFamily::IPV6;
        std::erase_if(candidates,
                      [family](const AddressCandidate& candidate) { return candidate.address.get_family() != family; });
    }

    if (record_type == RecordKind::AAAA) {
        std::erase_if(candidates, [](const AddressCandidate& candidate) {
            return candidate.flags.tentative || candidate.flags.dad_failed || candidate.flags.deprecated;
        });
        if (!policy.allow_local_link) {
            std::erase_if(candidates,
                          [](const AddressCandidate& candidate) { return candidate.address.is_link_local(); });
        }
        if (!policy.allow_ula) {
            std::erase_if(candidates, [](const AddressCandidate& candidate) { return candidate.address.is_ula(); });
        }
        for (const auto& candidate : candidates) {
            if (!candidate.flags.temporary) {
                return candidate.address;
            }
        }
    }

    if (candidates.empty()) {
        return std::nullopt;
    }
    return candidates.front().address;
}

std::optional<InetAddress> select_address(std::vector<InetAddress> candidates, RecordKind record_type,
                                          const AddressPolicy& policy) {
    std::vector<AddressCandidate> wrapped;
    wrapped.reserve(candidates.size());
    for (auto& address : candidates) {
        wrapped.push_back(AddressCandidate{.address = std::move(address)});
    }
    return select_address(std::move(wrapped), record_type, policy);
}

}  // namespace domain
