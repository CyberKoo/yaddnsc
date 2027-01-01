#include "session.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <new>
#include <string_view>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "infrastructure/http/h2/stream_table.h"
#include "support/fmt.hpp"

namespace http::detail {

namespace {

constexpr std::uint32_t MAX_CLIENT_CONCURRENT_STREAMS = 1000U;

struct CallbacksDeleter {
    const Nghttp2Api* api{nullptr};

    void operator()(nghttp2_session_callbacks* ptr) const noexcept {
        if (ptr != nullptr && api != nullptr) {
            api->session_callbacks_del(ptr);
        }
    }
};

struct OptionDeleter {
    const Nghttp2Api* api{nullptr};

    void operator()(nghttp2_option* ptr) const noexcept {
        if (ptr != nullptr && api != nullptr) {
            api->option_del(ptr);
        }
    }
};

using CallbacksPtr = std::unique_ptr<nghttp2_session_callbacks, CallbacksDeleter>;
using OptionPtr = std::unique_ptr<nghttp2_option, OptionDeleter>;

[[nodiscard]] H2StreamCloseReason map_close_reason(const std::uint32_t error_code) noexcept {
    switch (error_code) {
        case NGHTTP2_NO_ERROR:
            return H2StreamCloseReason::NO_ERROR;
        case NGHTTP2_REFUSED_STREAM:
            return H2StreamCloseReason::REFUSED_STREAM;
        case NGHTTP2_CANCEL:
            return H2StreamCloseReason::CANCEL;
        default:
            return H2StreamCloseReason::OTHER_ERROR;
    }
}

extern "C" int yaddnsc_h2_on_begin_headers(nghttp2_session*, const nghttp2_frame* frame, void* user_data) {
    return static_cast<H2Session*>(user_data)->handle_begin_headers(frame);
}

extern "C" int yaddnsc_h2_on_header(nghttp2_session*, const nghttp2_frame* frame, const std::uint8_t* name,
                                    const std::size_t namelen, const std::uint8_t* value, const std::size_t valuelen,
                                    std::uint8_t, void* user_data) {
    return static_cast<H2Session*>(user_data)->handle_header(frame, name, namelen, value, valuelen);
}

extern "C" int yaddnsc_h2_on_frame_recv(nghttp2_session*, const nghttp2_frame* frame, void* user_data) {
    return static_cast<H2Session*>(user_data)->handle_frame_recv(frame);
}

extern "C" int yaddnsc_h2_on_data_chunk_recv(nghttp2_session*, std::uint8_t, const std::int32_t stream_id,
                                             const std::uint8_t* data, const std::size_t len, void* user_data) {
    return static_cast<H2Session*>(user_data)->handle_data_chunk_recv(stream_id, data, len);
}

extern "C" int yaddnsc_h2_on_stream_close(nghttp2_session*, const std::int32_t stream_id,
                                          const std::uint32_t error_code, void* user_data) {
    return static_cast<H2Session*>(user_data)->handle_stream_close(stream_id, error_code);
}

extern "C" int yaddnsc_h2_on_invalid_frame_recv(nghttp2_session*, const nghttp2_frame* frame, const int lib_error_code,
                                                void* user_data) {
    return static_cast<H2Session*>(user_data)->handle_invalid_frame_recv(frame, lib_error_code);
}

extern "C" ssize_t yaddnsc_h2_data_read(nghttp2_session*, const std::int32_t stream_id, std::uint8_t* buf,
                                        const std::size_t length, std::uint32_t* data_flags, nghttp2_data_source*,
                                        void* user_data) {
    return static_cast<H2Session*>(user_data)->handle_read_request_body(stream_id, buf, length, data_flags);
}

}  // namespace

ssize_t H2Session::handle_read_request_body(const std::int32_t stream_id, std::uint8_t* buf, const std::size_t length,
                                            std::uint32_t* data_flags) noexcept {
    const auto it = request_bodies_.find(stream_id);
    if (it == request_bodies_.end() || it->second.offset >= it->second.data.size()) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        return 0;
    }
    RequestBody& body = it->second;
    const std::size_t remaining = body.data.size() - body.offset;
    const std::size_t count = std::min(length, remaining);
    std::memcpy(buf, body.data.data() + body.offset, count);
    body.offset += count;
    if (body.offset >= body.data.size()) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
    }
    return static_cast<ssize_t>(count);
}

H2Session::H2Session(std::shared_ptr<const H2Runtime> runtime, H2StreamTable& table) noexcept
    : runtime_(std::move(runtime)), api_(&H2RuntimeAccess::api(*runtime_)), table_(table) {}

H2Session::~H2Session() noexcept {
    if (session_ != nullptr) {
        api().session_del(session_);
        session_ = nullptr;
    }
    request_bodies_.clear();
}

std::expected<std::unique_ptr<H2Session>, Error> H2Session::create(std::shared_ptr<const H2Runtime> runtime,
                                                                   H2StreamTable& table) {
    if (!runtime) {
        return std::unexpected(Error{ErrorCode::UNSUPPORTED_PROTOCOL, "HTTP/2 runtime is not loaded"});
    }
    auto session = std::unique_ptr<H2Session>(new H2Session(std::move(runtime), table));
    if (auto init = session->initialize(); !init.has_value()) {
        return std::unexpected(std::move(init.error()));
    }
    return session;
}

std::expected<void, Error> H2Session::initialize() {
    nghttp2_session_callbacks* raw_callbacks = nullptr;
    if (const int rv = api().session_callbacks_new(&raw_callbacks); rv != 0) {
        if (rv == NGHTTP2_ERR_NOMEM) {
            throw std::bad_alloc{};
        }
        return std::unexpected(Error{ErrorCode::UNSUPPORTED_PROTOCOL,
                                     fmt::format("nghttp2 callbacks init failed: {}", api().strerror(rv))});
    }
    CallbacksPtr callbacks{raw_callbacks, CallbacksDeleter{api_}};

    api().session_callbacks_set_on_begin_headers_callback(callbacks.get(), &yaddnsc_h2_on_begin_headers);
    api().session_callbacks_set_on_header_callback(callbacks.get(), &yaddnsc_h2_on_header);
    api().session_callbacks_set_on_frame_recv_callback(callbacks.get(), &yaddnsc_h2_on_frame_recv);
    api().session_callbacks_set_on_data_chunk_recv_callback(callbacks.get(), &yaddnsc_h2_on_data_chunk_recv);
    api().session_callbacks_set_on_stream_close_callback(callbacks.get(), &yaddnsc_h2_on_stream_close);
    api().session_callbacks_set_on_invalid_frame_recv_callback(callbacks.get(), &yaddnsc_h2_on_invalid_frame_recv);

    nghttp2_option* raw_option = nullptr;
    if (const int rv = api().option_new(&raw_option); rv != 0) {
        if (rv == NGHTTP2_ERR_NOMEM) {
            throw std::bad_alloc{};
        }
        return std::unexpected(
            Error{ErrorCode::UNSUPPORTED_PROTOCOL, fmt::format("nghttp2 option init failed: {}", api().strerror(rv))});
    }
    OptionPtr option{raw_option, OptionDeleter{api_}};

    api().option_set_max_settings(option.get(), H2_MAX_SETTINGS);
    api().option_set_max_outbound_ack(option.get(), H2_MAX_OUTBOUND_ACK);
    api().option_set_no_closed_streams(option.get(), 1);
    api().option_set_max_deflate_dynamic_table_size(option.get(), H2_MAX_DEFLATE_DYNAMIC_TABLE_SIZE);

    if (const int rv = api().session_client_new2(&session_, callbacks.get(), this, option.get()); rv != 0) {
        if (rv == NGHTTP2_ERR_NOMEM) {
            throw std::bad_alloc{};
        }
        return std::unexpected(
            Error{ErrorCode::UNSUPPORTED_PROTOCOL, fmt::format("nghttp2 session init failed: {}", api().strerror(rv))});
    }

    const std::array<nghttp2_settings_entry, 2> settings = {{
        {NGHTTP2_SETTINGS_ENABLE_PUSH, 0U},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, H2_INITIAL_STREAM_WINDOW_SIZE},
    }};
    if (const int rv = api().submit_settings(session_, NGHTTP2_FLAG_NONE, settings.data(), settings.size()); rv != 0) {
        if (rv == NGHTTP2_ERR_NOMEM) {
            throw std::bad_alloc{};
        }
        fatal_error_ = true;
        return std::unexpected(
            Error{ErrorCode::CONNECTION_LOST, fmt::format("nghttp2 SETTINGS submit failed: {}", api().strerror(rv))});
    }
    if (const int rv = api().session_set_local_window_size(session_, NGHTTP2_FLAG_NONE, 0,
                                                           static_cast<std::int32_t>(H2_CONNECTION_WINDOW_SIZE));
        rv != 0) {
        if (rv == NGHTTP2_ERR_NOMEM) {
            throw std::bad_alloc{};
        }
        fatal_error_ = true;
        return std::unexpected(
            Error{ErrorCode::CONNECTION_LOST, fmt::format("nghttp2 window update failed: {}", api().strerror(rv))});
    }
    return {};
}

std::expected<std::int32_t, Error> H2Session::submit_request(const protocol::H2RequestHeaders& headers,
                                                             std::optional<std::string> body, const Method method,
                                                             const Limits& limits) {
    if (!is_healthy()) {
        return std::unexpected(Error{ErrorCode::CONNECTION_LOST, "HTTP/2 session is not healthy"});
    }

    std::vector<nghttp2_nv> nva;
    nva.reserve(headers.fields.size());
    for (const auto& field : headers.fields) {
        nghttp2_nv nv{};
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        nv.name = reinterpret_cast<std::uint8_t*>(const_cast<char*>(field.name.data()));
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        nv.value = reinterpret_cast<std::uint8_t*>(const_cast<char*>(field.value.data()));
        nv.namelen = field.name.size();
        nv.valuelen = field.value.size();
        nv.flags = field.no_index ? NGHTTP2_NV_FLAG_NO_INDEX : NGHTTP2_NV_FLAG_NONE;
        nva.push_back(nv);
    }

    std::optional<RequestBody> req_body;
    nghttp2_data_provider provider{};
    nghttp2_data_provider* provider_ptr = nullptr;
    if (body.has_value() && !body->empty()) {
        req_body.emplace(RequestBody{.data = std::move(*body), .offset = 0});
        provider.source.ptr = nullptr;
        provider.read_callback = &yaddnsc_h2_data_read;
        provider_ptr = &provider;
    }

    const std::int32_t stream_id =
        api().submit_request(session_, nullptr, nva.data(), nva.size(), provider_ptr, nullptr);
    if (stream_id < 0) {
        if (stream_id == NGHTTP2_ERR_NOMEM) {
            fatal_error_ = true;
            throw std::bad_alloc{};
        }
        return std::unexpected(Error{ErrorCode::INVALID_REQUEST,
                                     fmt::format("nghttp2 submit_request failed: {}", api().strerror(stream_id))});
    }

    if (req_body.has_value()) {
        try {
            request_bodies_.insert_or_assign(stream_id, std::move(*req_body));
        } catch (...) {
            fatal_error_ = true;
            [[maybe_unused]] const int rv =
                api().submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_CANCEL);
            throw;
        }
    }
    bool registered = false;
    try {
        registered = table_.register_stream(stream_id, method, limits);
    } catch (...) {
        cancel_stream(stream_id);
        throw;
    }
    if (!registered) {
        cancel_stream(stream_id);
        return std::unexpected(Error{ErrorCode::CONNECTION_LOST, "Failed to register HTTP/2 stream"});
    }
    return stream_id;
}

void H2Session::cancel_stream(const std::int32_t stream_id) noexcept {
    if (session_ == nullptr || stream_id <= 0) {
        return;
    }
    // Keep any queued request body alive in `request_bodies_` until nghttp2
    // reports `on_stream_close` (or session teardown) so pending data reads
    // never observe a prematurely removed entry.
    const int rv = api().submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_CANCEL);
    if (rv != 0 && rv != NGHTTP2_ERR_INVALID_ARGUMENT) {
        fatal_error_ = true;
    }
}

void H2Session::send_goaway_no_error() noexcept {
    if (session_ == nullptr || fatal_error_) {
        return;
    }
    const std::int32_t last_id = api().session_get_last_proc_stream_id(session_);
    [[maybe_unused]] const int rv =
        api().submit_goaway(session_, NGHTTP2_FLAG_NONE, last_id, NGHTTP2_NO_ERROR, nullptr, 0);
}

std::expected<void, Error> H2Session::receive(const std::span<const std::uint8_t> bytes) {
    if (bytes.empty()) {
        return {};
    }
    const ssize_t rv = api().session_mem_recv(session_, bytes.data(), bytes.size());
    if (callback_oom_ || rv == NGHTTP2_ERR_NOMEM) {
        callback_oom_ = false;
        fatal_error_ = true;
        throw std::bad_alloc{};
    }
    if (rv < 0 || callback_error_) {
        fatal_error_ = true;
        const char* reason = rv < 0 ? api().strerror(static_cast<int>(rv)) : "callback failure";
        return std::unexpected(
            Error{ErrorCode::RESPONSE_PARSE_FAILED, fmt::format("HTTP/2 receive failed: {}", reason)});
    }
    return {};
}

std::expected<std::span<const std::uint8_t>, Error> H2Session::next_outbound_chunk() {
    const std::uint8_t* data_ptr = nullptr;
    const ssize_t rv = api().session_mem_send(session_, &data_ptr);
    if (rv == NGHTTP2_ERR_NOMEM) {
        fatal_error_ = true;
        throw std::bad_alloc{};
    }
    if (rv < 0) {
        fatal_error_ = true;
        return std::unexpected(Error{ErrorCode::CONNECTION_LOST,
                                     fmt::format("HTTP/2 send failed: {}", api().strerror(static_cast<int>(rv)))});
    }
    if (rv == 0 || data_ptr == nullptr) {
        return std::span<const std::uint8_t>{};
    }
    return std::span<const std::uint8_t>{data_ptr, static_cast<std::size_t>(rv)};
}

bool H2Session::want_read() const noexcept {
    return session_ != nullptr && api().session_want_read(session_) != 0;
}

bool H2Session::want_write() const noexcept {
    return session_ != nullptr && api().session_want_write(session_) != 0;
}

std::uint32_t H2Session::max_concurrent_streams() const noexcept {
    return peer_max_concurrent_streams_;
}

bool H2Session::is_healthy() const noexcept {
    return session_ != nullptr && !fatal_error_ && !callback_error_ && !table_.goaway_received() &&
           (want_read() || want_write());
}

int H2Session::handle_begin_headers(const nghttp2_frame* frame) noexcept {
    if (frame->hd.type != NGHTTP2_HEADERS || frame->hd.stream_id <= 0) {
        return 0;
    }
    try {
        const auto action = table_.on_begin_headers(frame->hd.stream_id);
        if (action == H2HeaderAction::RESET_STREAM) {
            [[maybe_unused]] const int rv =
                api().submit_rst_stream(session_, NGHTTP2_FLAG_NONE, frame->hd.stream_id, NGHTTP2_CANCEL);
            return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
        }
        return 0;
    } catch (const std::bad_alloc&) {
        callback_oom_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    } catch (...) {
        callback_error_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
}

int H2Session::handle_header(const nghttp2_frame* frame, const std::uint8_t* name, const std::size_t namelen,
                             const std::uint8_t* value, const std::size_t valuelen) noexcept {
    if (frame->hd.type != NGHTTP2_HEADERS || frame->hd.stream_id <= 0) {
        return 0;
    }
    try {
        const std::string_view name_sv{reinterpret_cast<const char*>(name), namelen};
        const std::string_view value_sv{reinterpret_cast<const char*>(value), valuelen};
        const auto action = table_.on_header(frame->hd.stream_id, name_sv, value_sv);
        if (action == H2HeaderAction::RESET_STREAM) {
            [[maybe_unused]] const int rv =
                api().submit_rst_stream(session_, NGHTTP2_FLAG_NONE, frame->hd.stream_id, NGHTTP2_CANCEL);
            return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
        }
        return 0;
    } catch (const std::bad_alloc&) {
        callback_oom_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    } catch (...) {
        callback_error_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
}

int H2Session::handle_frame_recv(const nghttp2_frame* frame) noexcept {
    try {
        if (frame->hd.type == NGHTTP2_HEADERS && (frame->hd.flags & NGHTTP2_FLAG_END_HEADERS) != 0 &&
            frame->hd.stream_id > 0) {
            const bool end_stream = (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0;
            const auto action = table_.on_headers_complete(frame->hd.stream_id, end_stream);
            if (action == H2HeaderAction::RESET_STREAM) {
                [[maybe_unused]] const int rv =
                    api().submit_rst_stream(session_, NGHTTP2_FLAG_NONE, frame->hd.stream_id, NGHTTP2_CANCEL);
            }
            return 0;
        }
        if (frame->hd.type == NGHTTP2_SETTINGS && (frame->hd.flags & NGHTTP2_FLAG_ACK) == 0) {
            const std::uint32_t remote_max =
                api().session_get_remote_settings(session_, NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS);
            peer_max_concurrent_streams_ = std::min(remote_max, MAX_CLIENT_CONCURRENT_STREAMS);
            return 0;
        }
        if (frame->hd.type == NGHTTP2_GOAWAY) {
            SPDLOG_DEBUG("HTTP/2 received GOAWAY, last stream {}, error code {}", frame->goaway.last_stream_id,
                         frame->goaway.error_code);
            table_.on_goaway(frame->goaway.last_stream_id);
            return 0;
        }
        return 0;
    } catch (const std::bad_alloc&) {
        callback_oom_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    } catch (...) {
        callback_error_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
}

int H2Session::handle_data_chunk_recv(const std::int32_t stream_id, const std::uint8_t* data,
                                      const std::size_t len) noexcept {
    try {
        const auto action = table_.on_data(stream_id, std::span<const std::uint8_t>{data, len});
        if (action == H2HeaderAction::RESET_STREAM) {
            [[maybe_unused]] const int rv =
                api().submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_CANCEL);
        }
        return 0;
    } catch (const std::bad_alloc&) {
        callback_oom_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    } catch (...) {
        callback_error_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
}

int H2Session::handle_stream_close(const std::int32_t stream_id, const std::uint32_t error_code) noexcept {
    try {
        if (error_code != NGHTTP2_NO_ERROR) {
            SPDLOG_DEBUG("HTTP/2 stream {} closed with error code {}", stream_id, error_code);
        }
        request_bodies_.erase(stream_id);
        table_.on_stream_close(stream_id, map_close_reason(error_code), error_code);
        return 0;
    } catch (const std::bad_alloc&) {
        callback_oom_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    } catch (...) {
        callback_error_ = true;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
}

int H2Session::handle_invalid_frame_recv(const nghttp2_frame* frame, const int lib_error_code) noexcept {
    SPDLOG_DEBUG("HTTP/2 received invalid frame type {} on stream {}: {}", static_cast<int>(frame->hd.type),
                 frame->hd.stream_id, api().strerror(lib_error_code));
    return 0;
}

}  // namespace http::detail
