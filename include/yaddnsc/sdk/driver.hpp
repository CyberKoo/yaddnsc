#ifndef YADDNSC_SDK_DRIVER_HPP
#define YADDNSC_SDK_DRIVER_HPP

/// Synchronous C++ driver helpers and entry points. Existing includes continue
/// to re-export the common HTTP, logging, JSON and Retry-After helpers.
#include <yaddnsc/sdk/detail/driver_instance.hpp>  // IWYU pragma: export
#include <yaddnsc/sdk/detail/driver_types.hpp>     // IWYU pragma: export
#include <yaddnsc/sdk/driver_abi.h>                // IWYU pragma: export
#include <yaddnsc/sdk/driver_common.hpp>           // IWYU pragma: export
#include <yaddnsc/sdk/log.hpp>                     // IWYU pragma: export
#include <yaddnsc/sdk/run_update.hpp>              // IWYU pragma: export

/// Emit ABI descriptor and the sync execution group, including optional validation.
#define YADDNSC_DEFINE_DRIVER(DriverClass, driver_name, driver_description, driver_author, driver_version,             \
                              driver_capabilities, minimum_abi_minor)                                                  \
    YADDNSC_DEFINE_DESCRIPTOR(driver_name, driver_description, driver_author, driver_version, driver_capabilities,     \
                              minimum_abi_minor, 0)                                                                    \
    extern "C" YADDNSC_SDK_EXPORT yaddnsc_status yaddnsc_driver_create(                                                \
        const yaddnsc_host_services* services, yaddnsc_driver** out_driver, yaddnsc_error* out_error) {                \
        return ::yaddnsc::sdk::detail::create_driver<DriverClass, minimum_abi_minor>(services, out_driver, out_error); \
    }                                                                                                                  \
    extern "C" YADDNSC_SDK_EXPORT void yaddnsc_driver_destroy(yaddnsc_driver* driver) {                                \
        ::yaddnsc::sdk::detail::destroy_driver(driver);                                                                \
    }                                                                                                                  \
    extern "C" YADDNSC_SDK_EXPORT yaddnsc_status yaddnsc_driver_update(                                                \
        yaddnsc_driver* driver, const yaddnsc_update_request* request, yaddnsc_error* out_error) {                     \
        return ::yaddnsc::sdk::detail::update_driver(driver, request, out_error);                                      \
    }                                                                                                                  \
    extern "C" YADDNSC_SDK_EXPORT yaddnsc_status yaddnsc_driver_validate(                                              \
        yaddnsc_driver* driver, yaddnsc_string driver_param_json, yaddnsc_error* out_error) {                          \
        return ::yaddnsc::sdk::detail::validate_driver(driver, driver_param_json, out_error);                          \
    }

#endif  // YADDNSC_SDK_DRIVER_HPP
