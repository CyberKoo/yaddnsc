//
// ip_source — shared IP-source result type.
//

#ifndef YADDNSC_INFRASTRUCTURE_IP_SOURCE_DETAIL_RESULT_H
#define YADDNSC_INFRASTRUCTURE_IP_SOURCE_DETAIL_RESULT_H

#include <expected>
#include <vector>

#include "domain/error/error.h"
#include "domain/network/address_policy.h"

namespace ipsource {

/// Result of one source lookup: candidate addresses with optional kernel flags,
/// or a structured failure.
using Result = std::expected<std::vector<domain::AddressCandidate>, domain::IpSourceError>;

}  // namespace ipsource

#endif  // YADDNSC_INFRASTRUCTURE_IP_SOURCE_DETAIL_RESULT_H
