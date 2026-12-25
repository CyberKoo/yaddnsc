#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_ENTRY_ERROR_HPP
#define YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_ENTRY_ERROR_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string_view>
#include <utility>

#include <yaddnsc/sdk/driver_abi.h>

namespace plugin::detail {

/// Allocation-free copy into a thread-local 512-byte firewall buffer.
/// The returned view remains valid until the next firewall error on this thread.
[[nodiscard]] std::string_view copy_thread_local_error(std::string_view message, std::string_view fallback) noexcept;

/// Allocation-free firewall error report. The borrowed message remains valid
/// until the next entry error on the same thread.
void write_entry_error(yaddnsc_error& out_error, std::string_view message,
                       yaddnsc_status status = YADDNSC_STATUS_INTERNAL_ERROR) noexcept;

/// Log a create-contract violation (plugin returned an error after writing a
/// non-null handle) without allowing exceptions to escape.
void log_create_contract_violation(std::string_view mode_label, std::string_view driver_name,
                                   std::string_view path) noexcept;

/// Owns no plugin pointers: destroy may overwrite the instance or the
/// thread-local diagnostics that this snapshot preserves.
struct CreateErrorSnapshot {
    std::array<char, 512> message{};
    std::size_t size{0};
    std::uint32_t retry{0};
    bool valid{false};

    CreateErrorSnapshot(yaddnsc_status status, const yaddnsc_error& error, std::uint32_t capacity) noexcept;
};

/// Firewall around a non-create plugin C ABI entry point.
template<typename EntryFn, typename Call>
[[nodiscard]] yaddnsc_status invoke_entry(EntryFn entry, const std::string_view missing_message,
                                          const yaddnsc_status missing_status, const std::string_view unknown_message,
                                          yaddnsc_error& out_error, Call&& call) noexcept {
    if (entry == nullptr) {
        write_entry_error(out_error, missing_message, missing_status);
        return missing_status;
    }
    try {
        return call();
    } catch (const std::exception& error) {
        write_entry_error(out_error, error.what());
    } catch (...) {
        write_entry_error(out_error, unknown_message);
    }
    return YADDNSC_STATUS_INTERNAL_ERROR;
}

/// Firewall around sync/async plugin create entry points, including leaked
/// handle destruction and error-snapshot preservation on contract violation.
template<typename Handle, typename CreateFn, typename DestroyFn, typename Call>
[[nodiscard]] yaddnsc_status invoke_create_entry(CreateFn create_fn, DestroyFn&& destroy_fn, Handle** out_driver,
                                                 yaddnsc_error& out_error, const std::string_view driver_name,
                                                 const std::string_view path, const std::string_view mode_label,
                                                 const std::string_view missing_message,
                                                 const std::string_view unknown_message,
                                                 const std::string_view null_handle_message, Call&& call) noexcept {
    if (out_driver == nullptr) {
        write_entry_error(out_error, "out_driver must not be null", YADDNSC_STATUS_INVALID_ARGUMENT);
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }
    *out_driver = nullptr;
    if (create_fn == nullptr) {
        write_entry_error(out_error, missing_message, YADDNSC_STATUS_INVALID_ARGUMENT);
        return YADDNSC_STATUS_INVALID_ARGUMENT;
    }

    const std::uint32_t error_capacity = out_error.struct_size;
    yaddnsc_status status = YADDNSC_STATUS_INTERNAL_ERROR;
    try {
        status = call();
    } catch (const std::exception& error) {
        out_error.struct_size = error_capacity;
        write_entry_error(out_error, error.what());
        status = YADDNSC_STATUS_INTERNAL_ERROR;
    } catch (...) {
        out_error.struct_size = error_capacity;
        write_entry_error(out_error, unknown_message);
        status = YADDNSC_STATUS_INTERNAL_ERROR;
    }

    if (status != YADDNSC_STATUS_OK) {
        if (*out_driver != nullptr) {
            const auto cleanup = [&destroy_fn](Handle* driver) noexcept { destroy_fn(driver); };
            std::unique_ptr<Handle, decltype(cleanup)> failed_driver(std::exchange(*out_driver, nullptr), cleanup);
            const CreateErrorSnapshot snapshot(status, out_error, error_capacity);
            failed_driver.reset();
            log_create_contract_violation(mode_label, driver_name, path);

            if (snapshot.valid) {
                out_error.struct_size = error_capacity;
                write_entry_error(out_error, {snapshot.message.data(), snapshot.size}, status);
                out_error.retry_after_seconds = snapshot.retry;
            } else {
                out_error = {};
            }
        }
        return status;
    }
    if (*out_driver == nullptr) {
        write_entry_error(out_error, null_handle_message);
        return YADDNSC_STATUS_INTERNAL_ERROR;
    }
    return status;
}

}  // namespace plugin::detail

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_DETAIL_ENTRY_ERROR_HPP
