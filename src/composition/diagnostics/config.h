#ifndef YADDNSC_COMPOSITION_DIAGNOSTICS_CONFIG_H
#define YADDNSC_COMPOSITION_DIAGNOSTICS_CONFIG_H

namespace app {
struct ConfigShowRequest;
struct ConfigTestRequest;
}  // namespace app

namespace composition::detail {
class ProcessLogging;
}  // namespace composition::detail

namespace composition::detail {
[[nodiscard]] int run_config_show(const app::ConfigShowRequest& request);
[[nodiscard]] int run_config_test(const app::ConfigTestRequest& request, const detail::ProcessLogging& logging);
}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_DIAGNOSTICS_CONFIG_H
