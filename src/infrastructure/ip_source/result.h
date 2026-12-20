//
// ip_source — shared IP-source result type.
//

#ifndef YADDNSC_INFRASTRUCTURE_IP_SOURCE_RESULT_H
#define YADDNSC_INFRASTRUCTURE_IP_SOURCE_RESULT_H

#include <vector>

#include <expected>

#include "domain/address_policy.h"
#include "domain/error/error.h"

namespace ipsource {

/// Result of one source lookup: candidate addresses with optional kernel flags,
/// or a structured failure.
using Result = std::expected<std::vector<domain::AddressCandidate>, domain::IpSourceError>;

}  // namespace ipsource

#endif  // YADDNSC_INFRASTRUCTURE_IP_SOURCE_RESULT_H
