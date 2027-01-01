#include "stream_table.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "coro/notification.hpp"
#include "infrastructure/http/h2/headers.h"
#include "support/fmt.hpp"

namespace http::detail {

namespace {

constexpr std::string_view PSEUDO_STATUS = ":status";

[[nodiscard]] bool body_must_be_empty(const Method method, const int status) noexcept {
    return method == Method::HEAD || status == 204 || status == 304;
}

}  // namespace

bool H2StreamTable::register_stream(const std::int32_t stream_id, const Method method, const Limits limits) {
    if (stream_id <= 0 || streams_.contains(stream_id)) {
        return false;
    }
    Entry entry;
    entry.request_method = method;
    entry.limits = limits;
    streams_.emplace(stream_id, std::move(entry));
    return true;
}

bool H2StreamTable::has_stream(const std::int32_t stream_id) const noexcept {
    return streams_.contains(stream_id);
}

std::size_t H2StreamTable::size() const noexcept {
    return streams_.size();
}

void H2StreamTable::set_waiter(const std::int32_t stream_id, coro::Notification* waiter) noexcept {
    if (waiter == nullptr) {
        return;
    }
    auto it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.result.has_value()) {
        waiter->notify();
        return;
    }
    it->second.waiter = waiter;
}

void H2StreamTable::clear_waiter(const std::int32_t stream_id, coro::Notification* waiter) noexcept {
    auto it = streams_.find(stream_id);
    if (it == streams_.end()) {
        return;
    }
    if (it->second.waiter == waiter) {
        it->second.waiter = nullptr;
    }
}

H2HeaderAction H2StreamTable::on_begin_headers(const std::int32_t stream_id) {
    auto it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.result.has_value()) {
        return H2HeaderAction::OK;
    }
    Entry& entry = it->second;
    if (!entry.final_headers_received) {
        entry.saw_status = false;
        entry.current_status = 0;
        entry.in_trailers = false;
        entry.headers.clear();
    } else {
        entry.in_trailers = true;
        entry.saw_status = false;
    }
    return H2HeaderAction::OK;
}

H2HeaderAction H2StreamTable::on_header(const std::int32_t stream_id, const std::string_view name,
                                        const std::string_view value) {
    auto it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.result.has_value()) {
        return H2HeaderAction::OK;
    }
    Entry& entry = it->second;

    const std::size_t entry_size = protocol::hpack_entry_size(name, value);
    constexpr auto MAX_SIZE = std::numeric_limits<std::size_t>::max();
    if (entry_size > MAX_SIZE - entry.header_bytes) {
        entry.header_bytes = MAX_SIZE;
    } else {
        entry.header_bytes += entry_size;
    }
    if (entry.header_bytes > entry.limits.max_header_bytes) {
        return fail_stream(entry, Error{ErrorCode::HEADERS_TOO_LARGE, "HTTP/2 response headers exceeded limit"});
    }

    if (const auto valid = protocol::validate_h2_response_header(name, value, entry.in_trailers); !valid.has_value()) {
        return fail_stream(entry, valid.error());
    }

    if (name == PSEUDO_STATUS) {
        if (entry.saw_status) {
            return fail_stream(entry, Error{ErrorCode::RESPONSE_PARSE_FAILED, "Duplicate HTTP/2 :status header"});
        }
        const auto parsed = protocol::parse_h2_status(value);
        if (!parsed.has_value()) {
            return fail_stream(entry, parsed.error());
        }
        entry.saw_status = true;
        entry.current_status = *parsed;
        return H2HeaderAction::OK;
    }

    if (!entry.in_trailers && !entry.saw_status) {
        return fail_stream(
            entry, Error{ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/2 header received before :status pseudo-header"});
    }

    if (entry.in_trailers) {
        entry.trailers.emplace(std::string(name), std::string(value));
    } else {
        entry.headers.emplace(std::string(name), std::string(value));
    }
    return H2HeaderAction::OK;
}

H2HeaderAction H2StreamTable::on_headers_complete(const std::int32_t stream_id, const bool end_stream) {
    auto it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.result.has_value()) {
        return H2HeaderAction::OK;
    }
    Entry& entry = it->second;

    if (entry.in_trailers) {
        if (!end_stream) {
            return fail_stream(entry,
                               Error{ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/2 trailer block missing END_STREAM"});
        }
        return H2HeaderAction::OK;
    }

    if (!entry.saw_status) {
        return fail_stream(entry, Error{ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/2 response missing :status header"});
    }
    if (entry.current_status == 101) {
        return fail_stream(entry,
                           Error{ErrorCode::UNSUPPORTED_PROTOCOL, "HTTP/2 does not support 101 Switching Protocols"});
    }
    if (entry.current_status >= 100 && entry.current_status <= 199) {
        if (end_stream) {
            return fail_stream(entry,
                               Error{ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/2 interim response ended the stream"});
        }
        ++entry.interim_count;
        if (entry.interim_count > entry.limits.max_interim_responses) {
            return fail_stream(entry,
                               Error{ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/2 interim response limit exceeded"});
        }
        entry.headers.clear();
        entry.saw_status = false;
        entry.current_status = 0;
        return H2HeaderAction::OK;
    }

    entry.final_headers_received = true;
    entry.final_status = entry.current_status;
    const auto parsed_cl = protocol::parse_h2_content_length(entry.headers);
    if (!parsed_cl.has_value()) {
        return fail_stream(entry, parsed_cl.error());
    }
    entry.expected_content_length = *parsed_cl;
    if (entry.expected_content_length.has_value() && *entry.expected_content_length > entry.limits.max_body_bytes &&
        entry.request_method != Method::HEAD) {
        return fail_stream(entry, Error{ErrorCode::BODY_TOO_LARGE, "HTTP/2 response content-length exceeded limit"});
    }
    return H2HeaderAction::OK;
}

H2HeaderAction H2StreamTable::on_data(const std::int32_t stream_id, const std::span<const std::uint8_t> chunk) {
    auto it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.result.has_value()) {
        return H2HeaderAction::OK;
    }
    Entry& entry = it->second;

    if (!entry.final_headers_received || entry.in_trailers) {
        return fail_stream(entry, Error{ErrorCode::RESPONSE_PARSE_FAILED, "Unexpected HTTP/2 DATA frame"});
    }
    if (chunk.size() > entry.limits.max_body_bytes - entry.body.size()) {
        return fail_stream(entry, Error{ErrorCode::BODY_TOO_LARGE, "HTTP/2 response body exceeded limit"});
    }
    entry.body.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
    if (entry.expected_content_length.has_value() && entry.body.size() > *entry.expected_content_length) {
        return fail_stream(entry,
                           Error{ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/2 response body exceeded content-length"});
    }
    return H2HeaderAction::OK;
}

void H2StreamTable::on_stream_close(const std::int32_t stream_id, const H2StreamCloseReason reason,
                                    const std::uint32_t raw_error_code) {
    auto it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.result.has_value()) {
        return;
    }
    Entry& entry = it->second;

    if (reason == H2StreamCloseReason::NO_ERROR) {
        if (!entry.final_headers_received) {
            complete_stream(
                entry, std::unexpected(ExchangeFailure{
                           Error{ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/2 stream closed without headers"}, false}));
            return;
        }
        if (entry.expected_content_length.has_value() &&
            !body_must_be_empty(entry.request_method, entry.final_status) &&
            entry.body.size() != *entry.expected_content_length) {
            complete_stream(
                entry, std::unexpected(ExchangeFailure{
                           Error{ErrorCode::RESPONSE_PARSE_FAILED, "HTTP/2 response body length mismatch"}, false}));
            return;
        }
        protocol::RawResponse raw{
            .status = entry.final_status,
            .framing =
                ResponseFraming{
                    .version = HttpVersion::V2,
                    .self_delimiting = true,
                    .connection_close = false,
                    .keep_alive = true,
                    .max = std::nullopt,
                    .timeout = std::nullopt,
                },
            .headers = std::move(entry.headers),
            .trailers = std::move(entry.trailers),
            .body = std::move(entry.body),
        };
        complete_stream(entry, std::move(raw));
        return;
    }

    if (reason == H2StreamCloseReason::REFUSED_STREAM) {
        complete_stream(
            entry, std::unexpected(ExchangeFailure{Error{ErrorCode::CONNECTION_LOST, "HTTP/2 stream refused by peer"},
                                                   /*definitely_unprocessed=*/true}));
        return;
    }

    complete_stream(
        entry,
        std::unexpected(ExchangeFailure{
            Error{ErrorCode::CONNECTION_LOST, fmt::format("HTTP/2 stream closed with error code {}", raw_error_code)},
            /*definitely_unprocessed=*/false}));
}

void H2StreamTable::on_goaway(const std::int32_t last_stream_id) {
    goaway_received_ = true;
    goaway_last_stream_id_ = std::min(goaway_last_stream_id_, last_stream_id);
    for (auto& [stream_id, entry] : streams_) {
        if (stream_id > last_stream_id && !entry.result.has_value()) {
            complete_stream(entry, std::unexpected(ExchangeFailure{
                                       Error{ErrorCode::CONNECTION_LOST, "HTTP/2 connection received GOAWAY"},
                                       /*definitely_unprocessed=*/true}));
        }
    }
}

void H2StreamTable::fail_all(const Error& error, const bool definitely_unprocessed) {
    for (auto& [stream_id, entry] : streams_) {
        (void) stream_id;
        if (!entry.result.has_value()) {
            complete_stream(entry, std::unexpected(ExchangeFailure{error, definitely_unprocessed}));
        }
    }
}

bool H2StreamTable::is_completed(const std::int32_t stream_id) const noexcept {
    const auto it = streams_.find(stream_id);
    return it == streams_.end() || it->second.result.has_value();
}

std::optional<std::expected<protocol::RawResponse, ExchangeFailure>> H2StreamTable::take_result(
    const std::int32_t stream_id) {
    auto it = streams_.find(stream_id);
    if (it == streams_.end()) {
        return std::nullopt;
    }
    auto result = std::move(it->second.result);
    streams_.erase(it);
    return result;
}

void H2StreamTable::erase_stream(const std::int32_t stream_id) noexcept {
    auto it = streams_.find(stream_id);
    if (it != streams_.end()) {
        it->second.waiter = nullptr;
        streams_.erase(it);
    }
}

void H2StreamTable::complete_stream(Entry& entry,
                                    std::expected<protocol::RawResponse, ExchangeFailure> outcome) noexcept {
    if (entry.result.has_value()) {
        return;
    }
    entry.result.emplace(std::move(outcome));
    coro::Notification* waiter = std::exchange(entry.waiter, nullptr);
    if (waiter != nullptr) {
        waiter->notify();
    }
}

H2HeaderAction H2StreamTable::fail_stream(Entry& entry, Error error, const bool definitely_unprocessed) noexcept {
    complete_stream(entry, std::unexpected(ExchangeFailure{std::move(error), definitely_unprocessed}));
    return H2HeaderAction::RESET_STREAM;
}

}  // namespace http::detail
