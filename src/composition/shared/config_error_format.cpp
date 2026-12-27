#include "config_error_format.h"

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "domain/error/error.h"

namespace composition::detail {

std::vector<std::string> collect_config_error_messages(std::span<const domain::ConfigError> errors) {
    std::vector<std::string> messages;
    messages.reserve(errors.size());
    for (const auto& error : errors) {
        messages.push_back(error.message);
    }
    return messages;
}

std::string format_config_errors(std::span<const domain::ConfigError> errors) {
    if (errors.empty()) {
        return {};
    }
    std::size_t total = errors.size() - 1;
    for (const auto& error : errors) {
        total += error.message.size();
    }
    std::string joined;
    joined.reserve(total);
    for (const auto& error : errors) {
        if (!joined.empty()) {
            joined += '\n';
        }
        joined += error.message;
    }
    return joined;
}

}  // namespace composition::detail
