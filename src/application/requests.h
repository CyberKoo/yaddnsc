#ifndef YADDNSC_APPLICATION_REQUESTS_H
#define YADDNSC_APPLICATION_REQUESTS_H

#include <string>
#include <string_view>
#include <variant>

#include "domain/dns/record_kind.h"

namespace app {

/// Default configuration path shared by application requests and the CLI adapter.
inline constexpr std::string_view DEFAULT_CONFIG_PATH = "config.json";

/// Semantic input for the long-running daemon mode. The CLI adapter owns argv,
/// option spelling and conversion into this value; the daemon never sees CLI types.
struct DaemonRequest {
    std::string config_path{DEFAULT_CONFIG_PATH};
};

/// Semantic inputs for one-shot diagnostic use cases. The CLI adapter owns argv,
/// option spelling and conversion into these values.
struct DriverListRequest {
    std::string config_path{DEFAULT_CONFIG_PATH};
};

struct DriverInfoRequest {
    std::string config_path{DEFAULT_CONFIG_PATH};
    std::string name;
};

struct InterfaceListRequest {};

struct InterfaceIpRequest {
    std::string name;
};

struct DnsResolveRequest {
    std::string config_path{DEFAULT_CONFIG_PATH};
    std::string host;
    domain::RecordKind type{domain::RecordKind::A};
};

struct DnsResolverRequest {
    std::string config_path{DEFAULT_CONFIG_PATH};
};

struct ConfigShowRequest {
    std::string config_path{DEFAULT_CONFIG_PATH};
};

struct ConfigTestRequest {
    std::string config_path{DEFAULT_CONFIG_PATH};
    /// Suppresses success output and diagnostic logging (even with a global log-level override).
    bool quiet{false};
};

struct InfoRequest {};

/// Closed set of one-shot diagnostic requests. Separate from DaemonRequest so
/// diagnostic execution and the daemon process mode share no request variant.
using DiagnosticRequest =
    std::variant<DriverListRequest, DriverInfoRequest, InterfaceListRequest, InterfaceIpRequest, DnsResolveRequest,
                 DnsResolverRequest, ConfigShowRequest, ConfigTestRequest, InfoRequest>;

}  // namespace app

#endif  // YADDNSC_APPLICATION_REQUESTS_H
