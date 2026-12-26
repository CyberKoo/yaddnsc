#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_ERROR_ADAPTER_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_ERROR_ADAPTER_H

#include <glaze/core/context.hpp>

#include "infrastructure/config/diagnostics/types.h"

namespace config::diagnostic {

[[nodiscard]] ParseFailure adapt_error(glz::error_code code);

}  // namespace config::diagnostic

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_ERROR_ADAPTER_H
