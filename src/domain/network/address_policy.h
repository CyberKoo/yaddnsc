#ifndef YADDNSC_DOMAIN_NETWORK_ADDRESS_POLICY_H
#define YADDNSC_DOMAIN_NETWORK_ADDRESS_POLICY_H

#include <initializer_list>
#include <optional>
#include <span>

#include "domain/network/inet_address.h"

namespace domain {
enum class RecordKind;

/// Kernel/source address state flags relevant to address selection.
struct AddressFlags {
    bool tentative{false};   ///< Duplicate Address Detection (DAD) still in progress
    bool dad_failed{false};  ///< DAD failed or duplicated — address is unusable
    bool deprecated{false};  ///< Deprecated prefix (preferred lifetime expired)
    bool temporary{false};   ///< RFC 4941 / RFC 8981 privacy temporary address

    [[nodiscard]] bool operator==(const AddressFlags&) const noexcept = default;
};

/// One candidate address paired with its optional kernel state flags.
struct AddressCandidate {
    InetAddress address;
    AddressFlags flags{};

    [[nodiscard]] bool operator==(const AddressCandidate&) const noexcept = default;
};

/// Address selection policy for a subdomain update.
///
/// Pure domain rules for filtering and ranking candidate addresses.
struct AddressPolicy {
    bool allow_ula{false};         ///< Allow ULA (fc00::/7) for AAAA candidates
    bool allow_local_link{false};  ///< Allow link-local (fe80::/10) for AAAA candidates
};

/// Apply the address policy and pick the address to publish (single-pass, zero-copy).
///
/// Rules:
///  - A and AAAA candidates must match the record's address family;
///  - for AAAA, tentative, DAD-failed, and deprecated addresses are excluded;
///  - ULA and link-local filtering applies only to AAAA;
///  - an empty candidate list (before or after filtering) means "no address";
///  - for AAAA, stable (non-temporary) addresses are preferred over temporary
///    privacy addresses while preserving source order within each tier;
///  - otherwise, the first surviving candidate wins.
[[nodiscard]] std::optional<InetAddress> select_address(std::span<const AddressCandidate> candidates,
                                                        RecordKind record_type, const AddressPolicy& policy) noexcept;

/// Convenience overload for candidates without kernel address flags.
[[nodiscard]] std::optional<InetAddress> select_address(std::span<const InetAddress> candidates, RecordKind record_type,
                                                        const AddressPolicy& policy) noexcept;

/// Initializer-list convenience overload for inline candidate sets.
[[nodiscard]] std::optional<InetAddress> select_address(std::initializer_list<InetAddress> candidates,
                                                        RecordKind record_type, const AddressPolicy& policy) noexcept;

}  // namespace domain

#endif  // YADDNSC_DOMAIN_NETWORK_ADDRESS_POLICY_H
