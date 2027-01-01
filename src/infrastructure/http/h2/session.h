//
// http/h2 — synchronous nghttp2 client session wrapper.
//
// Zero coroutine or StepStream dependencies: translates between H2StreamTable
// events and raw byte buffers through the runtime-loaded Nghttp2Api table.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_H2_SESSION_H
#define YADDNSC_INFRASTRUCTURE_HTTP_H2_SESSION_H

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>

#include <nghttp2/nghttp2.h>

#include "infrastructure/http/error.h"
#include "infrastructure/http/h2/api.h"
#include "infrastructure/http/h2/headers.h"
#include "infrastructure/http/protocol/types.h"

namespace http::detail {

class H2StreamTable;

inline constexpr std::uint32_t H2_INITIAL_STREAM_WINDOW_SIZE = 256U * 1024U;
inline constexpr std::uint32_t H2_CONNECTION_WINDOW_SIZE = 1024U * 1024U;
inline constexpr std::uint32_t H2_DEFAULT_MAX_CONCURRENT_STREAMS = 100U;
inline constexpr std::size_t H2_MAX_SETTINGS = 32U;
inline constexpr std::size_t H2_MAX_OUTBOUND_ACK = 1000U;
inline constexpr std::size_t H2_MAX_DEFLATE_DYNAMIC_TABLE_SIZE = 4096U;

/// Owns one nghttp2 client session and bridges callbacks into H2StreamTable.
/// Loop-thread only; not thread-safe.
class H2Session final {
public:
    H2Session(const H2Session&) = delete;
    H2Session& operator=(const H2Session&) = delete;
    H2Session(H2Session&&) = delete;
    H2Session& operator=(H2Session&&) = delete;
    ~H2Session() noexcept;

    [[nodiscard]] static std::expected<std::unique_ptr<H2Session>, Error> create(
        std::shared_ptr<const H2Runtime> runtime, H2StreamTable& table);

    /// Submit one validated request; registers the stream in H2StreamTable on success.
    /// Throws std::bad_alloc if nghttp2 reports NGHTTP2_ERR_NOMEM.
    [[nodiscard]] std::expected<std::int32_t, Error> submit_request(const protocol::H2RequestHeaders& headers,
                                                                    std::optional<std::string> body, Method method,
                                                                    const Limits& limits);

    void cancel_stream(std::int32_t stream_id) noexcept;
    void send_goaway_no_error() noexcept;

    /// Feed inbound bytes into nghttp2; rethrows std::bad_alloc on callback or library OOM.
    [[nodiscard]] std::expected<void, Error> receive(std::span<const std::uint8_t> bytes);

    /// Pull the next outbound frame slice; valid until the next receive/send call.
    /// Throws std::bad_alloc if nghttp2 reports NGHTTP2_ERR_NOMEM.
    [[nodiscard]] std::expected<std::span<const std::uint8_t>, Error> next_outbound_chunk();

    [[nodiscard]] bool want_read() const noexcept;
    [[nodiscard]] bool want_write() const noexcept;
    [[nodiscard]] std::uint32_t max_concurrent_streams() const noexcept;
    [[nodiscard]] bool is_healthy() const noexcept;

    // Internal callback hooks (called from the C trampolines in h2_session.cpp).
    int handle_begin_headers(const nghttp2_frame* frame) noexcept;
    int handle_header(const nghttp2_frame* frame, const std::uint8_t* name, std::size_t namelen,
                      const std::uint8_t* value, std::size_t valuelen) noexcept;
    int handle_frame_recv(const nghttp2_frame* frame) noexcept;
    int handle_data_chunk_recv(std::int32_t stream_id, const std::uint8_t* data, std::size_t len) noexcept;
    int handle_stream_close(std::int32_t stream_id, std::uint32_t error_code) noexcept;
    int handle_invalid_frame_recv(const nghttp2_frame* frame, int lib_error_code) noexcept;
    ssize_t handle_read_request_body(std::int32_t stream_id, std::uint8_t* buf, std::size_t length,
                                     std::uint32_t* data_flags) noexcept;

private:
    struct RequestBody {
        std::string data;
        std::size_t offset{0};
    };

    H2Session(std::shared_ptr<const H2Runtime> runtime, H2StreamTable& table) noexcept;
    [[nodiscard]] std::expected<void, Error> initialize();

    [[nodiscard]] const Nghttp2Api& api() const noexcept { return *api_; }

    // Declaration order invariant: runtime_ MUST outlive session_.
    std::shared_ptr<const H2Runtime> runtime_;
    const Nghttp2Api* api_{nullptr};
    H2StreamTable& table_;
    nghttp2_session* session_{nullptr};
    std::unordered_map<std::int32_t, RequestBody> request_bodies_;
    std::uint32_t peer_max_concurrent_streams_{H2_DEFAULT_MAX_CONCURRENT_STREAMS};
    bool fatal_error_{false};
    bool callback_oom_{false};
    bool callback_error_{false};
};

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_H2_SESSION_H
