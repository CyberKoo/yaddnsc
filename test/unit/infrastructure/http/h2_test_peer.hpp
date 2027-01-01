//
// Test-only in-memory nghttp2 server session helper (zero sockets, zero wall-clock).
// Uses H2RuntimeAccess plus support::SharedLibrary to resolve server-only symbols
// from the same runtime-loaded libnghttp2 shared object.
//

#ifndef YADDNSC_TEST_UNIT_INFRASTRUCTURE_HTTP_H2_TEST_PEER_HPP
#define YADDNSC_TEST_UNIT_INFRASTRUCTURE_HTTP_H2_TEST_PEER_HPP

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nghttp2/nghttp2.h>

#include "infrastructure/http/h2/api.h"
#include "infrastructure/http/h2_runtime.h"
#include "support/platform/shared_library.h"

namespace test_h2 {

struct PeerRequest {
    std::int32_t stream_id{0};
    std::multimap<std::string, std::string> headers;
    std::vector<std::pair<std::string, std::string>> raw_headers;
    std::vector<std::uint8_t> header_flags;
    std::string body;
    bool end_stream{false};
};

struct PeerResponse {
    std::string status{"200"};
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::vector<std::pair<std::string, std::string>> trailers;
    bool defer_headers{false};
};

class InMemoryServerPeer final {
public:
    using OnRequestCallback = std::function<void(InMemoryServerPeer&, const PeerRequest&)>;
    using OnRstCallback = std::function<void(std::int32_t)>;

    static std::unique_ptr<InMemoryServerPeer> create(std::shared_ptr<const http::H2Runtime> runtime) {
        if (!runtime) {
            return nullptr;
        }
        auto lib = support::SharedLibrary::open(std::string(runtime->library_path()));
        if (!lib.has_value()) {
            return nullptr;
        }
        auto server_new =
            reinterpret_cast<decltype(&::nghttp2_session_server_new)>(lib->resolve("nghttp2_session_server_new"));
        auto submit_response =
            reinterpret_cast<decltype(&::nghttp2_submit_response)>(lib->resolve("nghttp2_submit_response"));
        auto submit_headers =
            reinterpret_cast<decltype(&::nghttp2_submit_headers)>(lib->resolve("nghttp2_submit_headers"));
        auto submit_data = reinterpret_cast<decltype(&::nghttp2_submit_data)>(lib->resolve("nghttp2_submit_data"));
        auto submit_trailer =
            reinterpret_cast<decltype(&::nghttp2_submit_trailer)>(lib->resolve("nghttp2_submit_trailer"));
        if (server_new == nullptr || submit_response == nullptr || submit_headers == nullptr ||
            submit_data == nullptr || submit_trailer == nullptr) {
            return nullptr;
        }

        auto peer = std::unique_ptr<InMemoryServerPeer>(
            new InMemoryServerPeer(std::move(runtime), std::move(*lib), server_new, submit_response, submit_headers,
                                   submit_data, submit_trailer));
        if (!peer->init()) {
            return nullptr;
        }
        return peer;
    }

    ~InMemoryServerPeer() noexcept {
        if (session_ != nullptr) {
            api_->session_del(session_);
            session_ = nullptr;
        }
    }

    InMemoryServerPeer(const InMemoryServerPeer&) = delete;
    InMemoryServerPeer& operator=(const InMemoryServerPeer&) = delete;

    void set_on_request(OnRequestCallback cb) { on_request_ = std::move(cb); }

    void set_on_rst(OnRstCallback cb) { on_rst_ = std::move(cb); }

    bool receive(const std::vector<std::uint8_t>& bytes) {
        if (bytes.empty()) {
            return true;
        }
        return api_->session_mem_recv(session_, bytes.data(), bytes.size()) >= 0;
    }

    bool receive(std::span<const std::uint8_t> bytes) {
        if (bytes.empty()) {
            return true;
        }
        return api_->session_mem_recv(session_, bytes.data(), bytes.size()) >= 0;
    }

    std::vector<std::uint8_t> flush() {
        std::vector<std::uint8_t> out;
        for (;;) {
            const std::uint8_t* ptr = nullptr;
            const ssize_t n = api_->session_mem_send(session_, &ptr);
            if (n <= 0 || ptr == nullptr) {
                break;
            }
            out.insert(out.end(), ptr, ptr + static_cast<std::size_t>(n));
        }
        return out;
    }

    bool send_response(const std::int32_t stream_id, const PeerResponse& resp) {
        std::vector<nghttp2_nv> nva;
        nva.push_back(make_nv(":status", resp.status));
        for (const auto& [k, v] : resp.headers) {
            nva.push_back(make_nv(k, v));
        }

        if (resp.trailers.empty()) {
            std::unique_ptr<BodyState> body_state;
            nghttp2_data_provider dp{};
            nghttp2_data_provider* dp_ptr = nullptr;
            if (!resp.body.empty()) {
                body_state = std::make_unique<BodyState>(BodyState{this, stream_id, resp.body, 0, {}});
                dp.source.ptr = body_state.get();
                dp.read_callback = &read_body_cb;
                dp_ptr = &dp;
            }
            const int rv = submit_response_(session_, stream_id, nva.data(), nva.size(), dp_ptr);
            if (rv != 0) {
                return false;
            }
            if (body_state != nullptr) {
                bodies_[stream_id] = std::move(body_state);
            }
            return true;
        }

        if (submit_headers_(session_, NGHTTP2_FLAG_END_HEADERS, stream_id, nullptr, nva.data(), nva.size(), nullptr) !=
            0) {
            return false;
        }
        if (!resp.body.empty()) {
            auto body_state = std::make_unique<BodyState>(BodyState{this, stream_id, resp.body, 0, resp.trailers});
            nghttp2_data_provider dp{};
            dp.source.ptr = body_state.get();
            dp.read_callback = &read_body_cb;
            if (submit_data_(session_, NGHTTP2_FLAG_NONE, stream_id, &dp) != 0) {
                return false;
            }
            bodies_[stream_id] = std::move(body_state);
            return true;
        }
        std::vector<nghttp2_nv> tr;
        for (const auto& [k, v] : resp.trailers) {
            tr.push_back(make_nv(k, v));
        }
        return submit_trailer_(session_, stream_id, tr.data(), tr.size()) == 0;
    }

    bool send_rst_stream(const std::int32_t stream_id, const std::uint32_t error_code) {
        return api_->submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream_id, error_code) == 0;
    }

    bool send_goaway(const std::int32_t last_stream_id, const std::uint32_t error_code = NGHTTP2_NO_ERROR) {
        return api_->submit_goaway(session_, NGHTTP2_FLAG_NONE, last_stream_id, error_code, nullptr, 0) == 0;
    }

    bool send_settings(const std::vector<nghttp2_settings_entry>& settings) {
        return api_->submit_settings(session_, NGHTTP2_FLAG_NONE, settings.data(), settings.size()) == 0;
    }

    [[nodiscard]] bool has_received_rst(const std::int32_t stream_id) const {
        return std::find(rst_streams_.begin(), rst_streams_.end(), stream_id) != rst_streams_.end();
    }

    [[nodiscard]] const std::vector<PeerRequest>& completed_requests() const noexcept { return completed_requests_; }

private:
    struct BodyState {
        InMemoryServerPeer* owner{nullptr};
        std::int32_t stream_id{0};
        std::string data;
        std::size_t offset{0};
        std::vector<std::pair<std::string, std::string>> trailers;
    };

    InMemoryServerPeer(std::shared_ptr<const http::H2Runtime> runtime, support::SharedLibrary lib,
                       decltype(&::nghttp2_session_server_new) server_new,
                       decltype(&::nghttp2_submit_response) submit_response,
                       decltype(&::nghttp2_submit_headers) submit_headers, decltype(&::nghttp2_submit_data) submit_data,
                       decltype(&::nghttp2_submit_trailer) submit_trailer)
        : runtime_(std::move(runtime)), api_(&http::detail::H2RuntimeAccess::api(*runtime_)), lib_(std::move(lib)),
          server_new_(server_new), submit_response_(submit_response), submit_headers_(submit_headers),
          submit_data_(submit_data), submit_trailer_(submit_trailer) {}

    static nghttp2_nv make_nv(const std::string_view k, const std::string_view v) noexcept {
        nghttp2_nv nv{};
        nv.name = reinterpret_cast<std::uint8_t*>(const_cast<char*>(k.data()));
        nv.value = reinterpret_cast<std::uint8_t*>(const_cast<char*>(v.data()));
        nv.namelen = k.size();
        nv.valuelen = v.size();
        nv.flags = NGHTTP2_NV_FLAG_NONE;
        return nv;
    }

    static ssize_t read_body_cb(nghttp2_session*, std::int32_t, std::uint8_t* buf, const std::size_t length,
                                std::uint32_t* data_flags, nghttp2_data_source* source, void*) {
        auto* state = static_cast<BodyState*>(source->ptr);
        const std::size_t remaining = state->data.size() - state->offset;
        const std::size_t count = std::min(length, remaining);
        if (count > 0) {
            std::memcpy(buf, state->data.data() + state->offset, count);
            state->offset += count;
        }
        if (state->offset >= state->data.size()) {
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            if (!state->trailers.empty()) {
                *data_flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
                std::vector<nghttp2_nv> tr;
                tr.reserve(state->trailers.size());
                for (const auto& [k, v] : state->trailers) {
                    tr.push_back(make_nv(k, v));
                }
                [[maybe_unused]] const int rv =
                    state->owner->submit_trailer_(state->owner->session_, state->stream_id, tr.data(), tr.size());
            }
        }
        return static_cast<ssize_t>(count);
    }

    static int on_begin_headers_cb(nghttp2_session*, const nghttp2_frame* frame, void* user_data) {
        auto* self = static_cast<InMemoryServerPeer*>(user_data);
        if (frame->hd.type == NGHTTP2_HEADERS && frame->hd.stream_id > 0) {
            auto& req = self->in_flight_[frame->hd.stream_id];
            req.stream_id = frame->hd.stream_id;
        }
        return 0;
    }

    static int on_header_cb(nghttp2_session*, const nghttp2_frame* frame, const std::uint8_t* name,
                            const std::size_t namelen, const std::uint8_t* value, const std::size_t valuelen,
                            const std::uint8_t flags, void* user_data) {
        auto* self = static_cast<InMemoryServerPeer*>(user_data);
        if (frame->hd.type == NGHTTP2_HEADERS && frame->hd.stream_id > 0) {
            auto& req = self->in_flight_[frame->hd.stream_id];
            std::string k{reinterpret_cast<const char*>(name), namelen};
            std::string v{reinterpret_cast<const char*>(value), valuelen};
            req.headers.emplace(k, v);
            req.raw_headers.emplace_back(std::move(k), std::move(v));
            req.header_flags.push_back(flags);
        }
        return 0;
    }

    static int on_data_cb(nghttp2_session*, std::uint8_t, const std::int32_t stream_id, const std::uint8_t* data,
                          const std::size_t len, void* user_data) {
        auto* self = static_cast<InMemoryServerPeer*>(user_data);
        auto& req = self->in_flight_[stream_id];
        req.body.append(reinterpret_cast<const char*>(data), len);
        return 0;
    }

    static int on_frame_recv_cb(nghttp2_session*, const nghttp2_frame* frame, void* user_data) {
        auto* self = static_cast<InMemoryServerPeer*>(user_data);
        if (frame->hd.type == NGHTTP2_RST_STREAM) {
            self->rst_streams_.push_back(frame->hd.stream_id);
            if (self->on_rst_) {
                self->on_rst_(frame->hd.stream_id);
            }
            return 0;
        }
        if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA) &&
            (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0 && frame->hd.stream_id > 0) {
            auto it = self->in_flight_.find(frame->hd.stream_id);
            if (it != self->in_flight_.end()) {
                it->second.end_stream = true;
                PeerRequest req = std::move(it->second);
                self->in_flight_.erase(it);
                self->completed_requests_.push_back(req);
                if (self->on_request_) {
                    self->on_request_(*self, req);
                }
            }
        }
        return 0;
    }

    static int on_stream_close_cb(nghttp2_session*, const std::int32_t stream_id, std::uint32_t, void* user_data) {
        auto* self = static_cast<InMemoryServerPeer*>(user_data);
        self->bodies_.erase(stream_id);
        return 0;
    }

    bool init() {
        nghttp2_session_callbacks* cb = nullptr;
        if (api_->session_callbacks_new(&cb) != 0) {
            return false;
        }
        api_->session_callbacks_set_on_begin_headers_callback(cb, &on_begin_headers_cb);
        api_->session_callbacks_set_on_header_callback(cb, &on_header_cb);
        api_->session_callbacks_set_on_data_chunk_recv_callback(cb, &on_data_cb);
        api_->session_callbacks_set_on_frame_recv_callback(cb, &on_frame_recv_cb);
        api_->session_callbacks_set_on_stream_close_callback(cb, &on_stream_close_cb);
        const int rv = server_new_(&session_, cb, this);
        api_->session_callbacks_del(cb);
        if (rv != 0) {
            return false;
        }
        const nghttp2_settings_entry entry{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 100U};
        return api_->submit_settings(session_, NGHTTP2_FLAG_NONE, &entry, 1) == 0;
    }

    std::shared_ptr<const http::H2Runtime> runtime_;
    const http::detail::Nghttp2Api* api_{nullptr};
    support::SharedLibrary lib_;
    decltype(&::nghttp2_session_server_new) server_new_{nullptr};
    decltype(&::nghttp2_submit_response) submit_response_{nullptr};
    decltype(&::nghttp2_submit_headers) submit_headers_{nullptr};
    decltype(&::nghttp2_submit_data) submit_data_{nullptr};
    decltype(&::nghttp2_submit_trailer) submit_trailer_{nullptr};
    nghttp2_session* session_{nullptr};

    std::unordered_map<std::int32_t, PeerRequest> in_flight_;
    std::unordered_map<std::int32_t, std::unique_ptr<BodyState>> bodies_;
    std::vector<PeerRequest> completed_requests_;
    std::vector<std::int32_t> rst_streams_;
    OnRequestCallback on_request_;
    OnRstCallback on_rst_;
};

}  // namespace test_h2

#endif  // YADDNSC_TEST_UNIT_INFRASTRUCTURE_HTTP_H2_TEST_PEER_HPP
