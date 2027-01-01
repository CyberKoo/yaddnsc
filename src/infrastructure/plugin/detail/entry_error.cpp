#include "entry_error.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>

#include <spdlog/spdlog.h>

namespace plugin::detail {

CreateErrorSnapshot::CreateErrorSnapshot(const yaddnsc_status status, const yaddnsc_error& error,
                                         const std::uint32_t capacity) noexcept {
    valid = yaddnsc_status_is_valid(status) && capacity >= YADDNSC_ERROR_MIN_SIZE &&
            error.struct_size >= YADDNSC_ERROR_MIN_SIZE && error.struct_size <= capacity && error.status == status &&
            yaddnsc_string_is_valid(error.message);
    if (valid) {
        retry = error.retry_after_seconds;
        size = std::min(error.message.size, message.size() - 1);
        if (size != 0) {
            std::memcpy(message.data(), error.message.data, size);
        }
    }
}

std::string_view copy_thread_local_error(const std::string_view message, const std::string_view fallback) noexcept {
    constexpr std::size_t capacity = 512;
    thread_local std::array<char, capacity> storage{};
    const std::string_view source = message.data() == nullptr ? fallback : message;
    const std::size_t size = std::min(source.size(), storage.size() - 1);
    if (size != 0) {
        std::memcpy(storage.data(), source.data(), size);
    }
    storage[size] = '\0';
    return {storage.data(), size};
}

void write_entry_error(yaddnsc_error& out_error, const std::string_view message, const yaddnsc_status status) noexcept {
    if (out_error.struct_size < YADDNSC_ERROR_MIN_SIZE) {
        return;
    }
    const std::string_view copied = copy_thread_local_error(message, "plugin entry threw");
    out_error.status = status;
    out_error.retry_after_seconds = 0;
    out_error.message = yaddnsc_string{copied.data(), copied.size()};
    out_error.struct_size = out_error.struct_size < static_cast<std::uint32_t>(sizeof(yaddnsc_error))
                                ? out_error.struct_size
                                : static_cast<std::uint32_t>(sizeof(yaddnsc_error));
}

void log_create_contract_violation(const std::string_view mode_label, const std::string_view driver_name,
                                   const std::string_view path) noexcept {
    try {
        SPDLOG_ERROR(R"(Driver "{}" from "{}" violated the {} contract: failure after storing a handle; destroyed it)",
                     driver_name, path, mode_label);
    } catch (...) {
    }
}

}  // namespace plugin::detail
