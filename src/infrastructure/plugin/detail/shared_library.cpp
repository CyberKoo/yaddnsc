#include "shared_library.h"

#include <expected>
#include <utility>

#include <dlfcn.h>

namespace plugin {

SharedLibrary::SharedLibrary(void* handle, std::string path) noexcept : handle_(handle), path_(std::move(path)) {}

std::expected<SharedLibrary, std::string> SharedLibrary::open(std::string path) {
    // dlopen() takes a C string: a path with an embedded NUL would be
    // truncated, and the call would load a different image than requested.
    if (path.find('\0') != std::string::npos) {
        return std::unexpected("Shared library path contains an embedded NUL byte");
    }

    void* raw_handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (raw_handle == nullptr) {
        const char* error = ::dlerror();
        return std::unexpected(error != nullptr ? error : "unknown dlopen error");
    }

    return SharedLibrary{raw_handle, std::move(path)};
}

SharedLibrary::~SharedLibrary() noexcept {
    if (handle_ != nullptr) {
        ::dlclose(handle_);
    }
}

SharedLibrary::SharedLibrary(SharedLibrary&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)), path_(std::move(other.path_)) {}

SharedLibrary& SharedLibrary::operator=(SharedLibrary&& other) noexcept {
    if (this != &other) {
        if (handle_ != nullptr) {
            ::dlclose(handle_);
        }
        handle_ = std::exchange(other.handle_, nullptr);
        path_ = std::move(other.path_);
    }
    return *this;
}

void* SharedLibrary::resolve(const char* name) const noexcept {
    if (handle_ == nullptr || name == nullptr) {
        return nullptr;
    }
    ::dlerror();  // clear any stale error before calling dlsym
    void* symbol = ::dlsym(handle_, name);
    return ::dlerror() != nullptr ? nullptr : symbol;
}

}  // namespace plugin
