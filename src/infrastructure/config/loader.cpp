//
// config — Glaze-free façade for loading validated runtime/diagnostic config slices.
//

#include "loader.h"

#include <expected>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/config/detail/config.h"
#include "infrastructure/config/detail/normalizer.h"
#include "infrastructure/config/detail/redaction.h"
#include "infrastructure/config/detail/static_validator.h"

namespace config {

Document::Document(std::unique_ptr<AppConfig> raw) noexcept : raw_(std::move(raw)) {}

Document::Document(Document&&) noexcept = default;
Document& Document::operator=(Document&&) noexcept = default;
Document::~Document() noexcept = default;

Document Document::from_raw(AppConfig raw) {
    return Document{std::make_unique<AppConfig>(std::move(raw))};
}

const AppConfig& Document::raw() const {
    if (raw_ == nullptr) {
        throw std::logic_error("config::Document accessed after move");
    }
    return *raw_;
}

std::expected<Document, domain::ConfigError> load_file(const std::string& config_path) {
    return load_config(config_path).transform([](AppConfig raw) { return Document::from_raw(std::move(raw)); });
}

std::expected<ValidatedRuntimeDocument, std::vector<domain::ConfigError>> validate_runtime(Document document) {
    if (auto errors = validate_static(document.raw()); !errors.empty()) {
        return std::unexpected(std::move(errors));
    }
    return ValidatedRuntimeDocument{std::move(document)};
}

std::expected<ValidatedResolverDocument, std::vector<domain::ConfigError>> validate_resolver(Document document) {
    if (auto errors = validate_resolver(document.raw()); !errors.empty()) {
        return std::unexpected(std::move(errors));
    }
    return ValidatedResolverDocument{std::move(document)};
}

NormalizedConfig normalize_runtime(const ValidatedRuntimeDocument& document) {
    return normalize_with_warnings(document.raw());
}

domain::ResolverSettings normalize_resolver(const ValidatedResolverDocument& document) {
    const auto& raw = document.raw();
    return normalize_resolver_settings(raw.resolver, raw.bootstrap_dns);
}

domain::DriverSettings extract_driver_settings(const Document& document) {
    return normalize_driver_settings(document.raw().drivers);
}

RawResolverView extract_raw_resolver(const Document& document) {
    const auto& resolver = document.raw().resolver;
    return RawResolverView{
        .use_custom_servers = resolver.use_custom_servers,
        .servers = resolver.servers,
        .strategy = resolver.strategy,
    };
}

std::expected<std::string, domain::ConfigError> redact_json(const Document& document) {
    return redacted_json(AppConfig{document.raw()});
}

}  // namespace config
