//
// config — Glaze-free façade for loading validated runtime/diagnostic config slices.
//

#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_LOADER_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_LOADER_H

#include <expected>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "domain/config/dns_config.h"
#include "domain/config/runtime_config.h"
#include "domain/error/error.h"

namespace config {
struct AppConfig;

/// Glaze-free view of the raw resolver section for diagnostic inspection.
struct RawResolverView {
    bool use_custom_servers{false};
    std::vector<domain::DnsServer> servers{};
    domain::ResolverStrategy strategy{domain::ResolverStrategy::CONCURRENT};
};

/// Result of pure configuration normalization: normalized runtime configuration
/// plus any non-fatal deprecation/defaulting warnings for the caller to log.
struct NormalizedConfig {
    domain::RuntimeConfig config{};
    std::vector<std::string> warnings{};
};

class ValidatedRuntimeDocument;
class ValidatedResolverDocument;

/// Opaque, Glaze-free handle to a parsed configuration document.
/// Separates file I/O and JSON parsing from validation, normalization,
/// slice extraction, and credential redaction.
class Document {
public:
    Document(Document&&) noexcept;
    Document& operator=(Document&&) noexcept;
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;
    ~Document() noexcept;

    /// Wrap an already-constructed raw AppConfig (primarily for unit tests).
    [[nodiscard]] static Document from_raw(AppConfig raw);

private:
    explicit Document(std::unique_ptr<AppConfig> raw) noexcept;

    [[nodiscard]] const AppConfig& raw() const;

    std::unique_ptr<AppConfig> raw_;

    friend class ValidatedRuntimeDocument;
    friend class ValidatedResolverDocument;
    friend std::expected<Document, domain::ConfigError> load_file(const std::string& config_path);
    friend std::expected<ValidatedRuntimeDocument, std::vector<domain::ConfigError>> validate_runtime(
        Document document);
    friend std::expected<ValidatedResolverDocument, std::vector<domain::ConfigError>> validate_resolver(
        Document document);
    friend domain::DriverSettings extract_driver_settings(const Document& document);
    friend RawResolverView extract_raw_resolver(const Document& document);
    friend std::expected<std::string, domain::ConfigError> redact_json(const Document& document);
};

/// Type-level witness proving a Document passed full static runtime validation.
/// Constructible only via `validate_runtime()`.
class ValidatedRuntimeDocument {
public:
    ValidatedRuntimeDocument(ValidatedRuntimeDocument&&) noexcept = default;
    ValidatedRuntimeDocument& operator=(ValidatedRuntimeDocument&&) noexcept = default;
    ValidatedRuntimeDocument(const ValidatedRuntimeDocument&) = delete;
    ValidatedRuntimeDocument& operator=(const ValidatedRuntimeDocument&) = delete;
    ~ValidatedRuntimeDocument() noexcept = default;

private:
    explicit ValidatedRuntimeDocument(Document document) noexcept : document_(std::move(document)) {}

    [[nodiscard]] const AppConfig& raw() const { return document_.raw(); }

    Document document_;

    friend std::expected<ValidatedRuntimeDocument, std::vector<domain::ConfigError>> validate_runtime(
        Document document);
    friend NormalizedConfig normalize_runtime(const ValidatedRuntimeDocument& document);
};

/// Type-level witness proving a Document passed resolver/bootstrap validation.
/// Constructible only via `validate_resolver()`.
class ValidatedResolverDocument {
public:
    ValidatedResolverDocument(ValidatedResolverDocument&&) noexcept = default;
    ValidatedResolverDocument& operator=(ValidatedResolverDocument&&) noexcept = default;
    ValidatedResolverDocument(const ValidatedResolverDocument&) = delete;
    ValidatedResolverDocument& operator=(const ValidatedResolverDocument&) = delete;
    ~ValidatedResolverDocument() noexcept = default;

private:
    explicit ValidatedResolverDocument(Document document) noexcept : document_(std::move(document)) {}

    [[nodiscard]] const AppConfig& raw() const { return document_.raw(); }

    Document document_;

    friend std::expected<ValidatedResolverDocument, std::vector<domain::ConfigError>> validate_resolver(
        Document document);
    friend domain::ResolverSettings normalize_resolver(const ValidatedResolverDocument& document);
};

/// Read and parse a JSON configuration file into an opaque Document (I/O + parse only).
[[nodiscard]] std::expected<Document, domain::ConfigError> load_file(const std::string& config_path);

/// Run full static validation against a parsed configuration document.
/// On success, promotes the Document into a ValidatedRuntimeDocument.
[[nodiscard]] std::expected<ValidatedRuntimeDocument, std::vector<domain::ConfigError>> validate_runtime(
    Document document);

/// Run resolver and bootstrap static validation against a parsed configuration document.
/// On success, promotes the Document into a ValidatedResolverDocument.
[[nodiscard]] std::expected<ValidatedResolverDocument, std::vector<domain::ConfigError>> validate_resolver(
    Document document);

/// Purely normalize a validated runtime document into a RuntimeConfig and any warnings.
[[nodiscard]] NormalizedConfig normalize_runtime(const ValidatedRuntimeDocument& document);

/// Purely normalize only the resolver and bootstrap DNS settings from a validated document.
[[nodiscard]] domain::ResolverSettings normalize_resolver(const ValidatedResolverDocument& document);

/// Extract and normalize only the driver-loading settings from a parsed document.
[[nodiscard]] domain::DriverSettings extract_driver_settings(const Document& document);

/// Extract the unvalidated raw resolver section for diagnostic inspection.
[[nodiscard]] RawResolverView extract_raw_resolver(const Document& document);

/// Serialize a credential-redacted JSON representation of a parsed document.
[[nodiscard]] std::expected<std::string, domain::ConfigError> redact_json(const Document& document);

}  // namespace config

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_LOADER_H
