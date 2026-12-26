#include "config.h"

#include <cerrno>
#include <expected>
#include <fstream>
#include <iterator>
#include <string>

#include <glaze/glaze.hpp>
#include <yaddnsc/util/format.hpp>

#include "domain/error/error.h"
#include "infrastructure/config/detail/glaze_meta.hpp"  // IWYU pragma: keep
#include "infrastructure/config/diagnostics/error_adapter.h"
#include "infrastructure/config/diagnostics/parse_diagnostic.h"
#include "support/fmt.hpp"

// ===========================================================================
// Config::load_config — read and parse the JSON configuration file.
// ===========================================================================

std::expected<config::AppConfig, domain::ConfigError> config::load_config(const std::string& config_path) {
    // Open once directly instead of checking filesystem::exists() first to
    // avoid a TOCTOU race and redundant stat/open syscalls.
    errno = 0;
    std::ifstream file(config_path, std::ios::binary);
    if (!file.is_open()) {
        if (errno == ENOENT) {
            return std::unexpected(domain::ConfigError{domain::ConfigError::Code::FILE_READ_FAILED,
                                                       fmt::format("Config file \"{}\" does not exist", config_path)});
        }
        return std::unexpected(domain::ConfigError{
            domain::ConfigError::Code::FILE_READ_FAILED,
            config::diagnostic::describe_parse_error(
                config_path, "", 0, config::diagnostic::adapt_error(glz::error_code::file_open_failure))});
    }

    std::string buffer(std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{});
    if (file.bad()) {
        return std::unexpected(domain::ConfigError{
            domain::ConfigError::Code::FILE_READ_FAILED,
            config::diagnostic::describe_parse_error(
                config_path, "", 0, config::diagnostic::adapt_error(glz::error_code::file_open_failure))});
    }

    AppConfig cfg{};
    if (const auto ec = glz::read_json(cfg, buffer)) {
        // The message names the position, the key, and what that key accepts,
        // but never a configuration value: the file holds API credentials and
        // the message is logged as a fatal error.
        return std::unexpected(
            domain::ConfigError{domain::ConfigError::Code::PARSE_FAILED,
                                config::diagnostic::describe_parse_error(config_path, buffer, ec.count,
                                                                         config::diagnostic::adapt_error(ec.ec))});
    }

    return cfg;
}
