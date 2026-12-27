#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_SUGGESTION_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_SUGGESTION_H

#include <span>
#include <string>
#include <string_view>

namespace config::diagnostic {

/// Closest candidate to @p name, or "" when no candidate is close or two tie.
///
/// Backs the "did you mean" clause of an unknown-key message: the caller pairs
/// the returned spelling with the candidates it already lists.
[[nodiscard]] std::string closest_key(std::string_view name, std::span<const std::string> candidates);

}  // namespace config::diagnostic

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_SUGGESTION_H
