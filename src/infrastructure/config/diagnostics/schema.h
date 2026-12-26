#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_SCHEMA_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_SCHEMA_H

#include <string>
#include <vector>

#include "infrastructure/config/diagnostics/types.h"

namespace config::diagnostic {

/// Schema facts used by the decision layer; it emits no user-facing prose.
[[nodiscard]] Expectation expectation_for(const Path& path);
[[nodiscard]] std::vector<std::string> member_names_for(const Path& object_path);

}  // namespace config::diagnostic

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_SCHEMA_H
