#ifndef YADDNSC_CLI_PRESENTER_H
#define YADDNSC_CLI_PRESENTER_H

#include <cstdint>
#include <exception>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "domain/config/dns_config.h"

namespace app {
struct DnsResolveOutcome;
struct DriverListItem;
struct InterfaceInfo;
struct DriverDescription;
}  // namespace app

namespace domain {
class InetAddress;
struct DriverError;
}  // namespace domain

/// CLI presenter — maps command result objects to stdout/stderr text and
/// exit codes. Config adapters provide already-redacted JSON; presentation
/// owns output wording and quiet behavior, not secret classification.
/// Nothing in this file performs business I/O.
namespace cli {

/// Presentation category selecting a compatibility-stable config-test prefix.
struct ConfigTestError {
    enum class Kind { VERIFICATION, FATAL, GENERIC };
    Kind kind;
    std::vector<std::string> messages;
};

/// CLI-only outcome; quiet suppresses success output, not failure diagnostics.
struct ConfigTestOutcome {
    bool quiet{false};
    std::optional<ConfigTestError> error;
};

/// Endpoint of a configured DNS server, reduced to the parts the presenter
/// formats. Produced by the composition root, which owns URI parsing.
struct DnsServerEndpoint {
    std::string origin{};        ///< scheme://host[:port] of the parsed address
    std::string host_literal{};  ///< host as hostname or IP-literal
    std::string path{};          ///< path component; empty or "/" when absent
    bool has_scheme{false};      ///< the address carried a URI scheme
};

/// Presentation view of one configured DNS server: the configured text
/// plus the endpoint parsed from it. The endpoint is absent when the text
/// is not a valid URI, so an invalid configuration stays inspectable.
struct DnsServerView {
    std::string original{};  ///< configured address, verbatim
    std::uint16_t port{53};
    std::optional<DnsServerEndpoint> endpoint{};
};

/// `driver list` — summary of every loaded driver.
[[nodiscard]] int present_driver_list(std::span<const app::DriverListItem> items);

/// `driver info` — detail block for one driver.
[[nodiscard]] int present_driver_info(std::string_view name,
                                      const std::expected<app::DriverDescription, domain::DriverError>& result);

/// `interface list` — all interfaces with their addresses.
[[nodiscard]] int present_interface_list(std::span<const app::InterfaceInfo> items);

/// `interface ip` — addresses of one interface; a missing interface prints
/// the compatibility-stable "Error: Interface <name> not found" line and exits FAILURE.
[[nodiscard]] int present_interface_ip(std::string_view name,
                                       const std::optional<std::vector<domain::InetAddress>>& addresses);

/// `dns resolve` — typed lookup outcome; all lookup results exit SUCCESS.
[[nodiscard]] int present_dns_resolve(const app::DnsResolveOutcome& outcome);

/// `dns resolver` — configured resolver details; endpoint formatting is owned here.
[[nodiscard]] int present_dns_resolver(bool use_custom_servers, domain::ResolverStrategy strategy,
                                       std::span<const DnsServerView> servers);

/// `config show` — the parsed configuration as redacted JSON.
[[nodiscard]] int present_config_show(std::string_view json);

/// `config test` — validation outcome.
[[nodiscard]] int present_config_test(const ConfigTestOutcome& outcome);

/// `info` — build configuration block.
[[nodiscard]] int present_info(std::optional<std::string_view> http2_version = std::nullopt);

/// Shared catch-all for CLI and diagnostic commands: "Error: <message>" on stderr.
[[nodiscard]] int present_error(std::string_view message);
[[nodiscard]] int present_error(const std::exception& e);

}  // namespace cli

#endif  // YADDNSC_CLI_PRESENTER_H
