#ifndef YADDNSC_SDK_ASYNC_DRIVER_HPP
#define YADDNSC_SDK_ASYNC_DRIVER_HPP

/// Async plugin SDK (ABI 1.1), source-level only.
///
/// This is a separate interface from the sync Driver/Services/UpdateContext.
/// It provides a lazy Task, bounded HTTP exchange groups, and an entry macro
/// that emits only the async execution group. It never exposes host coroutine
/// types, STL objects, or C++ objects across the C ABI. Child continuations
/// rely on the driver_abi.h contract that HTTP events follow, never interrupt,
/// the begin/resume step that accepted their commands.

#include <yaddnsc/sdk/detail/async_instance.hpp>  // IWYU pragma: export
#include <yaddnsc/sdk/detail/async_types.hpp>     // IWYU pragma: export
#include <yaddnsc/sdk/driver_abi.h>               // IWYU pragma: export
#include <yaddnsc/sdk/driver_common.hpp>          // IWYU pragma: export
#include <yaddnsc/sdk/log.hpp>                    // IWYU pragma: export
#include <yaddnsc/sdk/run_update.hpp>             // IWYU pragma: export

/* ── Driver definition macro ──────────────────────────────────────────────*/

/// Emit get_descriptor plus the complete async execution group. The default
/// minimum host ABI is 1.1; use the _MIN form only when a higher minimum is a
/// real requirement.
#define YADDNSC_DEFINE_ASYNC_DRIVER(DriverClass, driver_name, driver_description, driver_author, driver_version, \
                                    driver_capabilities)                                                         \
    YADDNSC_DEFINE_ASYNC_DRIVER_MIN(DriverClass, driver_name, driver_description, driver_author, driver_version, \
                                    driver_capabilities, 1)

#define YADDNSC_DEFINE_ASYNC_DRIVER_MIN(DriverClass, driver_name, driver_description, driver_author, driver_version, \
                                        driver_capabilities, minimum_abi_minor)                                      \
    YADDNSC_DEFINE_DESCRIPTOR(driver_name, driver_description, driver_author, driver_version, driver_capabilities,   \
                              minimum_abi_minor, 1)                                                                  \
                                                                                                                     \
    extern "C" YADDNSC_SDK_EXPORT yaddnsc_status yaddnsc_driver_async_create(                                        \
        const yaddnsc_async_services* services, yaddnsc_async_driver** out_driver, yaddnsc_error* out_error) {       \
        return ::yaddnsc::sdk::detail::create_async_driver<DriverClass, (minimum_abi_minor)>(services, out_driver,   \
                                                                                             out_error);             \
    }                                                                                                                \
                                                                                                                     \
    extern "C" YADDNSC_SDK_EXPORT void yaddnsc_driver_async_destroy(yaddnsc_async_driver* driver) {                  \
        ::yaddnsc::sdk::detail::destroy_async_driver<DriverClass>(driver);                                           \
    }                                                                                                                \
                                                                                                                     \
    extern "C" YADDNSC_SDK_EXPORT yaddnsc_status yaddnsc_driver_update_async_begin(                                  \
        yaddnsc_async_driver* driver, const yaddnsc_update_request* request, yaddnsc_error* out_error) {             \
        return ::yaddnsc::sdk::detail::begin_async_driver<DriverClass>(driver, request, out_error);                  \
    }                                                                                                                \
                                                                                                                     \
    extern "C" YADDNSC_SDK_EXPORT yaddnsc_status yaddnsc_driver_update_async_resume(                                 \
        yaddnsc_async_driver* driver, const yaddnsc_event* event, yaddnsc_error* out_error) {                        \
        return ::yaddnsc::sdk::detail::resume_async_driver<DriverClass>(driver, event, out_error);                   \
    }                                                                                                                \
                                                                                                                     \
    extern "C" YADDNSC_SDK_EXPORT yaddnsc_status yaddnsc_driver_async_validate(                                      \
        yaddnsc_async_driver* driver, yaddnsc_string driver_param_json, yaddnsc_error* out_error) {                  \
        return ::yaddnsc::sdk::detail::validate_async_driver<DriverClass>(driver, driver_param_json, out_error);     \
    }

#endif  // YADDNSC_SDK_ASYNC_DRIVER_HPP
