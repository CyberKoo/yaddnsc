#ifndef YADDNSC_COMPOSITION_SHARED_CONFIG_ERROR_FORMAT_H
#define YADDNSC_COMPOSITION_SHARED_CONFIG_ERROR_FORMAT_H

#include <span>
#include <string>
#include <vector>

#include "domain/error/error.h"

namespace composition::detail {

/// Extract the human-readable messages from collected validation errors.
[[nodiscard]] std::vector<std::string> collect_config_error_messages(std::span<const domain::ConfigError> errors);

/// Join every collected validation error into one newline-delimited message.
[[nodiscard]] std::string format_config_errors(std::span<const domain::ConfigError> errors);

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_CONFIG_ERROR_FORMAT_H
