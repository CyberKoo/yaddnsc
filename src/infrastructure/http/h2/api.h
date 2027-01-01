//
// http/detail — nghttp2 classic ABI 14 dispatch table derived via decltype.
//
// Private to the HTTP/2 runtime and session translation units. Function pointer
// signatures come directly from the vendored upstream <nghttp2/nghttp2.h> so no
// ABI declarations are hand-written.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_H2_API_H
#define YADDNSC_INFRASTRUCTURE_HTTP_H2_API_H

#include <nghttp2/nghttp2.h>

#include "infrastructure/http/h2_runtime.h"

namespace http::detail {

/// Minimum accepted libnghttp2 version (1.41.0): guarantees
/// nghttp2_option_set_max_settings and nghttp2_option_set_max_outbound_ack.
inline constexpr int MIN_NGHTTP2_VERSION_NUM = 0x012900;

/// Resolved function pointers for the classic ABI 14 surface used by yaddnsc.
/// Deliberately excludes 1.61+ `nghttp2_*2` APIs so distro builds such as
/// Ubuntu 24.04 (libnghttp2 1.59.0) continue to load cleanly.
struct Nghttp2Api {
    decltype(&::nghttp2_version) version{nullptr};
    decltype(&::nghttp2_strerror) strerror{nullptr};

    decltype(&::nghttp2_session_callbacks_new) session_callbacks_new{nullptr};
    decltype(&::nghttp2_session_callbacks_del) session_callbacks_del{nullptr};
    decltype(&::nghttp2_session_callbacks_set_on_begin_headers_callback)
        session_callbacks_set_on_begin_headers_callback{nullptr};
    decltype(&::nghttp2_session_callbacks_set_on_header_callback) session_callbacks_set_on_header_callback{nullptr};
    decltype(&::nghttp2_session_callbacks_set_on_frame_recv_callback) session_callbacks_set_on_frame_recv_callback{
        nullptr};
    decltype(&::nghttp2_session_callbacks_set_on_data_chunk_recv_callback)
        session_callbacks_set_on_data_chunk_recv_callback{nullptr};
    decltype(&::nghttp2_session_callbacks_set_on_stream_close_callback) session_callbacks_set_on_stream_close_callback{
        nullptr};
    decltype(&::nghttp2_session_callbacks_set_on_invalid_frame_recv_callback)
        session_callbacks_set_on_invalid_frame_recv_callback{nullptr};

    decltype(&::nghttp2_option_new) option_new{nullptr};
    decltype(&::nghttp2_option_del) option_del{nullptr};
    decltype(&::nghttp2_option_set_no_auto_window_update) option_set_no_auto_window_update{nullptr};
    decltype(&::nghttp2_option_set_peer_max_concurrent_streams) option_set_peer_max_concurrent_streams{nullptr};
    decltype(&::nghttp2_option_set_max_deflate_dynamic_table_size) option_set_max_deflate_dynamic_table_size{nullptr};
    decltype(&::nghttp2_option_set_max_outbound_ack) option_set_max_outbound_ack{nullptr};
    decltype(&::nghttp2_option_set_max_settings) option_set_max_settings{nullptr};
    decltype(&::nghttp2_option_set_no_closed_streams) option_set_no_closed_streams{nullptr};

    decltype(&::nghttp2_session_client_new2) session_client_new2{nullptr};
    decltype(&::nghttp2_session_del) session_del{nullptr};
    decltype(&::nghttp2_session_mem_recv) session_mem_recv{nullptr};
    decltype(&::nghttp2_session_mem_send) session_mem_send{nullptr};
    decltype(&::nghttp2_session_want_read) session_want_read{nullptr};
    decltype(&::nghttp2_session_want_write) session_want_write{nullptr};
    decltype(&::nghttp2_session_consume) session_consume{nullptr};
    decltype(&::nghttp2_session_set_local_window_size) session_set_local_window_size{nullptr};
    decltype(&::nghttp2_session_get_remote_settings) session_get_remote_settings{nullptr};
    decltype(&::nghttp2_session_get_stream_user_data) session_get_stream_user_data{nullptr};
    decltype(&::nghttp2_session_set_stream_user_data) session_set_stream_user_data{nullptr};
    decltype(&::nghttp2_session_get_last_proc_stream_id) session_get_last_proc_stream_id{nullptr};

    decltype(&::nghttp2_submit_settings) submit_settings{nullptr};
    decltype(&::nghttp2_submit_request) submit_request{nullptr};
    decltype(&::nghttp2_submit_rst_stream) submit_rst_stream{nullptr};
    decltype(&::nghttp2_submit_goaway) submit_goaway{nullptr};
    decltype(&::nghttp2_submit_window_update) submit_window_update{nullptr};

    [[nodiscard]] bool complete() const noexcept {
        return version != nullptr && strerror != nullptr && session_callbacks_new != nullptr &&
               session_callbacks_del != nullptr && session_callbacks_set_on_begin_headers_callback != nullptr &&
               session_callbacks_set_on_header_callback != nullptr &&
               session_callbacks_set_on_frame_recv_callback != nullptr &&
               session_callbacks_set_on_data_chunk_recv_callback != nullptr &&
               session_callbacks_set_on_stream_close_callback != nullptr &&
               session_callbacks_set_on_invalid_frame_recv_callback != nullptr && option_new != nullptr &&
               option_del != nullptr && option_set_no_auto_window_update != nullptr &&
               option_set_peer_max_concurrent_streams != nullptr &&
               option_set_max_deflate_dynamic_table_size != nullptr && option_set_max_outbound_ack != nullptr &&
               option_set_max_settings != nullptr && option_set_no_closed_streams != nullptr &&
               session_client_new2 != nullptr && session_del != nullptr && session_mem_recv != nullptr &&
               session_mem_send != nullptr && session_want_read != nullptr && session_want_write != nullptr &&
               session_consume != nullptr && session_set_local_window_size != nullptr &&
               session_get_remote_settings != nullptr && session_get_stream_user_data != nullptr &&
               session_set_stream_user_data != nullptr && session_get_last_proc_stream_id != nullptr &&
               submit_settings != nullptr && submit_request != nullptr && submit_rst_stream != nullptr &&
               submit_goaway != nullptr && submit_window_update != nullptr;
    }
};

/// Controlled internal accessor so H2Session and unit tests can read the
/// dispatch table without leaking nghttp2 types from h2_runtime.h.
struct H2RuntimeAccess {
    [[nodiscard]] static const Nghttp2Api& api(const H2Runtime& runtime) noexcept;
};

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_H2_API_H
