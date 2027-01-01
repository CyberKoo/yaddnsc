//
// http — opaque handle to a runtime-loaded libnghttp2 shared library.
//
// Loaded once at startup via dlopen (RTLD_NOW | RTLD_LOCAL) and never linked
// directly. Exposes no nghttp2 or dynamic-loader headers to callers.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_H2_RUNTIME_H
#define YADDNSC_INFRASTRUCTURE_HTTP_H2_RUNTIME_H

#include <memory>
#include <string>
#include <string_view>

namespace http::detail {
struct H2RuntimeAccess;
}  // namespace http::detail

namespace http {

/// Immutable handle to a validated runtime-loaded libnghttp2 library.
class H2Runtime final {
public:
    H2Runtime(const H2Runtime&) = delete;
    H2Runtime& operator=(const H2Runtime&) = delete;
    H2Runtime(H2Runtime&&) = delete;
    H2Runtime& operator=(H2Runtime&&) = delete;
    ~H2Runtime() noexcept;

    /// Probe platform default library paths for libnghttp2 ABI 14 (>= 1.41.0).
    /// Returns nullptr if unavailable or incompatible.
    [[nodiscard]] static std::shared_ptr<const H2Runtime> load_default();

    /// Load and validate a specific libnghttp2 shared-library path.
    /// Returns nullptr if the file cannot be opened, is too old, or lacks
    /// required ABI 14 symbols.
    [[nodiscard]] static std::shared_ptr<const H2Runtime> load_from_path(std::string library_path);

    [[nodiscard]] std::string_view version() const noexcept;
    [[nodiscard]] int version_num() const noexcept;
    [[nodiscard]] std::string_view library_path() const noexcept;

private:
    struct Impl;
    explicit H2Runtime(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
    friend struct detail::H2RuntimeAccess;
};

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_H2_RUNTIME_H
