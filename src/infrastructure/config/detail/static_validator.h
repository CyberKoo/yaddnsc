#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_DETAIL_STATIC_VALIDATOR_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_DETAIL_STATIC_VALIDATOR_H

#include <vector>

#include "domain/error/error.h"

namespace config {
struct AppConfig;

/// Runs only resolver/bootstrap checks for the one-shot DNS diagnostic command.
[[nodiscard]] auto validate_resolver(const AppConfig& raw) -> std::vector<domain::ConfigError>;

/// Runs every static (environment-independent) configuration check and
/// collects ALL violations as values, in one stable configuration order.
/// Message wording is a compatibility contract and stays verbatim.
///
/// Environment-dependent checks (driver loaded, interface exists, driver
/// supports a configured record type) are NOT performed here; they remain in
/// app::validate_environment, which collects violations the same way.
[[nodiscard]] auto validate_static(const AppConfig& raw) -> std::vector<domain::ConfigError>;
}  // namespace config

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_DETAIL_STATIC_VALIDATOR_H
