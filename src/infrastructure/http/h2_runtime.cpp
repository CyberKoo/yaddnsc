#include "h2_runtime.h"

#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <nghttp2/nghttp2.h>
#include <spdlog/spdlog.h>

#include "infrastructure/http/h2/api.h"
#include "support/platform/shared_library.h"

namespace {

template<typename Fn>
    requires(std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>)
[[nodiscard]] bool resolve_fn(const support::SharedLibrary& library, const char* symbol_name, Fn& out) noexcept {
    out = reinterpret_cast<Fn>(library.resolve(symbol_name));  // NOLINT
    if (out == nullptr) {
        SPDLOG_DEBUG(R"(HTTP/2 runtime "{}": missing symbol "{}")", library.path(), symbol_name);
        return false;
    }
    return true;
}

[[nodiscard]] bool resolve_all(const support::SharedLibrary& library, http::detail::Nghttp2Api& api) noexcept {
    bool ok = true;
    ok = resolve_fn(library, "nghttp2_strerror", api.strerror) && ok;

    ok = resolve_fn(library, "nghttp2_session_callbacks_new", api.session_callbacks_new) && ok;
    ok = resolve_fn(library, "nghttp2_session_callbacks_del", api.session_callbacks_del) && ok;
    ok = resolve_fn(library, "nghttp2_session_callbacks_set_on_begin_headers_callback",
                    api.session_callbacks_set_on_begin_headers_callback) &&
         ok;
    ok = resolve_fn(library, "nghttp2_session_callbacks_set_on_header_callback",
                    api.session_callbacks_set_on_header_callback) &&
         ok;
    ok = resolve_fn(library, "nghttp2_session_callbacks_set_on_frame_recv_callback",
                    api.session_callbacks_set_on_frame_recv_callback) &&
         ok;
    ok = resolve_fn(library, "nghttp2_session_callbacks_set_on_data_chunk_recv_callback",
                    api.session_callbacks_set_on_data_chunk_recv_callback) &&
         ok;
    ok = resolve_fn(library, "nghttp2_session_callbacks_set_on_stream_close_callback",
                    api.session_callbacks_set_on_stream_close_callback) &&
         ok;
    ok = resolve_fn(library, "nghttp2_session_callbacks_set_on_invalid_frame_recv_callback",
                    api.session_callbacks_set_on_invalid_frame_recv_callback) &&
         ok;

    ok = resolve_fn(library, "nghttp2_option_new", api.option_new) && ok;
    ok = resolve_fn(library, "nghttp2_option_del", api.option_del) && ok;
    ok = resolve_fn(library, "nghttp2_option_set_no_auto_window_update", api.option_set_no_auto_window_update) && ok;
    ok = resolve_fn(library, "nghttp2_option_set_peer_max_concurrent_streams",
                    api.option_set_peer_max_concurrent_streams) &&
         ok;
    ok = resolve_fn(library, "nghttp2_option_set_max_deflate_dynamic_table_size",
                    api.option_set_max_deflate_dynamic_table_size) &&
         ok;
    ok = resolve_fn(library, "nghttp2_option_set_max_outbound_ack", api.option_set_max_outbound_ack) && ok;
    ok = resolve_fn(library, "nghttp2_option_set_max_settings", api.option_set_max_settings) && ok;
    ok = resolve_fn(library, "nghttp2_option_set_no_closed_streams", api.option_set_no_closed_streams) && ok;

    ok = resolve_fn(library, "nghttp2_session_client_new2", api.session_client_new2) && ok;
    ok = resolve_fn(library, "nghttp2_session_del", api.session_del) && ok;
    ok = resolve_fn(library, "nghttp2_session_mem_recv", api.session_mem_recv) && ok;
    ok = resolve_fn(library, "nghttp2_session_mem_send", api.session_mem_send) && ok;
    ok = resolve_fn(library, "nghttp2_session_want_read", api.session_want_read) && ok;
    ok = resolve_fn(library, "nghttp2_session_want_write", api.session_want_write) && ok;
    ok = resolve_fn(library, "nghttp2_session_consume", api.session_consume) && ok;
    ok = resolve_fn(library, "nghttp2_session_set_local_window_size", api.session_set_local_window_size) && ok;
    ok = resolve_fn(library, "nghttp2_session_get_remote_settings", api.session_get_remote_settings) && ok;
    ok = resolve_fn(library, "nghttp2_session_get_stream_user_data", api.session_get_stream_user_data) && ok;
    ok = resolve_fn(library, "nghttp2_session_set_stream_user_data", api.session_set_stream_user_data) && ok;
    ok = resolve_fn(library, "nghttp2_session_get_last_proc_stream_id", api.session_get_last_proc_stream_id) && ok;

    ok = resolve_fn(library, "nghttp2_submit_settings", api.submit_settings) && ok;
    ok = resolve_fn(library, "nghttp2_submit_request", api.submit_request) && ok;
    ok = resolve_fn(library, "nghttp2_submit_rst_stream", api.submit_rst_stream) && ok;
    ok = resolve_fn(library, "nghttp2_submit_goaway", api.submit_goaway) && ok;
    ok = resolve_fn(library, "nghttp2_submit_window_update", api.submit_window_update) && ok;

    return ok && api.complete();
}

#if defined(__APPLE__)
constexpr std::array<std::string_view, 3> DEFAULT_NGHTTP2_PATHS = {
    "libnghttp2.14.dylib",
    "/opt/homebrew/opt/libnghttp2/lib/libnghttp2.14.dylib",
    "/usr/local/opt/libnghttp2/lib/libnghttp2.14.dylib",
};
#else
constexpr std::array<std::string_view, 1> DEFAULT_NGHTTP2_PATHS = {
    "libnghttp2.so.14",
};
#endif

}  // namespace

namespace http {

struct H2Runtime::Impl {
    support::SharedLibrary library;
    detail::Nghttp2Api api;
    std::string version_str;
    int version_num{0};
};

H2Runtime::H2Runtime(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

H2Runtime::~H2Runtime() noexcept = default;

std::shared_ptr<const H2Runtime> H2Runtime::load_default() {
    for (const auto candidate : DEFAULT_NGHTTP2_PATHS) {
        if (auto runtime = load_from_path(std::string(candidate))) {
            return runtime;
        }
    }
    return nullptr;
}

std::shared_ptr<const H2Runtime> H2Runtime::load_from_path(std::string library_path) {
    auto opened = support::SharedLibrary::open(std::move(library_path));
    if (!opened.has_value()) {
        SPDLOG_DEBUG("HTTP/2 runtime unavailable: {}", opened.error());
        return nullptr;
    }

    auto impl = std::make_unique<Impl>();
    impl->library = std::move(*opened);

    if (!resolve_fn(impl->library, "nghttp2_version", impl->api.version)) {
        return nullptr;
    }

    const nghttp2_info* info = impl->api.version(0);
    if (info == nullptr || info->version_str == nullptr || info->version_str[0] == '\0') {
        SPDLOG_DEBUG(R"(HTTP/2 runtime "{}": nghttp2_version returned invalid info)", impl->library.path());
        return nullptr;
    }
    if (info->version_num < detail::MIN_NGHTTP2_VERSION_NUM) {
        SPDLOG_DEBUG(R"(HTTP/2 runtime "{}" version {} 0x{:06x} is older than required 0x{:06x})", impl->library.path(),
                     info->version_str, info->version_num, detail::MIN_NGHTTP2_VERSION_NUM);
        return nullptr;
    }

    if (!resolve_all(impl->library, impl->api)) {
        return nullptr;
    }

    impl->version_str = info->version_str;
    impl->version_num = info->version_num;
    SPDLOG_DEBUG(R"(HTTP/2 runtime loaded from "{}", nghttp2 {}, 0x{:06x})", impl->library.path(), impl->version_str,
                 impl->version_num);
    return std::shared_ptr<const H2Runtime>(new H2Runtime(std::move(impl)));
}

std::string_view H2Runtime::version() const noexcept {
    return impl_->version_str;
}

int H2Runtime::version_num() const noexcept {
    return impl_->version_num;
}

std::string_view H2Runtime::library_path() const noexcept {
    return impl_->library.path();
}

namespace detail {

const Nghttp2Api& H2RuntimeAccess::api(const H2Runtime& runtime) noexcept {
    return runtime.impl_->api;
}

}  // namespace detail

}  // namespace http
