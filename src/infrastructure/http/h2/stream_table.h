//
// http/h2 — pure per-stream state machine for HTTP/2 responses.
//
// Zero nghttp2, StepStream, or coroutine dependencies: validates response
// headers, trailers, body limits, GOAWAY cutoffs, and completion notifications
// for concurrent HTTP/2 streams.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_H2_STREAM_TABLE_H
#define YADDNSC_INFRASTRUCTURE_HTTP_H2_STREAM_TABLE_H

#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

#include "infrastructure/http/detail/retry_policy.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/protocol/types.h"

namespace coro {
class Notification;
}  // namespace coro

namespace http::detail {

enum class H2StreamCloseReason : std::uint8_t {
    NO_ERROR,
    REFUSED_STREAM,
    CANCEL,
    OTHER_ERROR,
};

enum class H2HeaderAction : std::uint8_t {
    OK,
    RESET_STREAM,
};

/// Tracks in-flight and completed HTTP/2 streams on one connection.
/// Loop-thread only; not thread-safe.
class H2StreamTable final {
public:
    H2StreamTable() = default;
    H2StreamTable(const H2StreamTable&) = delete;
    H2StreamTable& operator=(const H2StreamTable&) = delete;
    H2StreamTable(H2StreamTable&&) = delete;
    H2StreamTable& operator=(H2StreamTable&&) = delete;
    ~H2StreamTable() = default;

    /// Register a newly submitted client stream (must be > 0 and unique).
    [[nodiscard]] bool register_stream(std::int32_t stream_id, Method method, Limits limits);

    [[nodiscard]] bool has_stream(std::int32_t stream_id) const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;

    /// Attach a single completion waiter; fires immediately if already done.
    void set_waiter(std::int32_t stream_id, coro::Notification* waiter) noexcept;

    /// Detach `waiter` only if it is the currently registered waiter.
    void clear_waiter(std::int32_t stream_id, coro::Notification* waiter) noexcept;

    [[nodiscard]] H2HeaderAction on_begin_headers(std::int32_t stream_id);
    [[nodiscard]] H2HeaderAction on_header(std::int32_t stream_id, std::string_view name, std::string_view value);
    [[nodiscard]] H2HeaderAction on_headers_complete(std::int32_t stream_id, bool end_stream);
    [[nodiscard]] H2HeaderAction on_data(std::int32_t stream_id, std::span<const std::uint8_t> chunk);
    void on_stream_close(std::int32_t stream_id, H2StreamCloseReason reason, std::uint32_t raw_error_code);
    void on_goaway(std::int32_t last_stream_id);
    void fail_all(const Error& error, bool definitely_unprocessed = false);

    [[nodiscard]] bool is_completed(std::int32_t stream_id) const noexcept;
    [[nodiscard]] std::optional<std::expected<protocol::RawResponse, ExchangeFailure>> take_result(
        std::int32_t stream_id);
    void erase_stream(std::int32_t stream_id) noexcept;

    [[nodiscard]] bool goaway_received() const noexcept { return goaway_received_; }

    [[nodiscard]] std::int32_t goaway_last_stream_id() const noexcept { return goaway_last_stream_id_; }

private:
    struct Entry {
        Method request_method{Method::GET};
        Limits limits{};
        std::size_t header_bytes{0};
        std::size_t interim_count{0};
        bool saw_status{false};
        int current_status{0};
        bool in_trailers{false};
        bool final_headers_received{false};
        int final_status{0};
        std::optional<std::size_t> expected_content_length{};
        std::multimap<std::string, std::string> headers;
        std::multimap<std::string, std::string> trailers;
        std::string body;
        std::optional<std::expected<protocol::RawResponse, ExchangeFailure>> result{};
        coro::Notification* waiter{nullptr};
    };

    void complete_stream(Entry& entry, std::expected<protocol::RawResponse, ExchangeFailure> outcome) noexcept;
    [[nodiscard]] H2HeaderAction fail_stream(Entry& entry, Error error, bool definitely_unprocessed = false) noexcept;

    std::unordered_map<std::int32_t, Entry> streams_;
    bool goaway_received_{false};
    std::int32_t goaway_last_stream_id_{std::numeric_limits<std::int32_t>::max()};
};

}  // namespace http::detail

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_H2_STREAM_TABLE_H
