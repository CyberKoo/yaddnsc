#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_PLUGIN_LOADER_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_PLUGIN_LOADER_H

#include <expected>
#include <memory>
#include <string>

#include "infrastructure/plugin/detail/plugin_error.h"

namespace plugin {
class PluginPackage;

/// Validate one driver image and produce an immutable protocol package.
/// Loading is single-threaded startup work; the returned package is safe to
/// share through its catalog and session leases.
[[nodiscard]] std::expected<std::shared_ptr<const PluginPackage>, PluginError> load_plugin(const std::string& path);
}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_PLUGIN_LOADER_H
