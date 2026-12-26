#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_RENDERER_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_RENDERER_H

#include <string>
#include <string_view>

namespace config {
namespace diagnostic {
struct Diagnosis;
}  // namespace diagnostic
}  // namespace config

namespace config::diagnostic {

/// Render an already-decided diagnosis. Does not inspect input, Glaze, or schema.
[[nodiscard]] std::string render(std::string_view config_path, const Diagnosis& diagnosis);

}  // namespace config::diagnostic

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_RENDERER_H
