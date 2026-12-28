//
// net — request/response convenience helper built on generic QuicStream.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_EXCHANGE_HPP
#define YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_EXCHANGE_HPP

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "coro/checkpoint.hpp"
#include "coro/task.hpp"
#include "infrastructure/network/transport/quic_connection.h"
#include "infrastructure/network/transport/quic_stream.h"

namespace net {

/// Open a bidirectional stream on @p connection, send @p request, send FIN,
/// and read the peer's response up to @p max_response_bytes until EOF.
///
/// Only this helper produces `QuicStreamErrorCode::RESPONSE_TOO_LARGE`;
/// ordinary `QuicStream` operations never return it.
[[nodiscard]] inline coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> exchange_quic_stream(
    QuicConnection& connection, const std::span<const std::uint8_t> request, const std::size_t max_response_bytes) {
    co_await coro::checkpoint();
    auto opened = co_await connection.open_stream(QuicStreamType::BIDI);
    if (!opened) {
        co_return std::unexpected(opened.error());
    }
    const std::unique_ptr<QuicStream> stream = std::move(*opened);

    if (auto sent = co_await stream->send_all_and_finish(request); !sent) {
        stream->close();
        co_return std::unexpected(sent.error());
    }

    std::vector<std::uint8_t> response;
    std::array<std::uint8_t, 4096> chunk;  // NOLINT(cppcoreguidelines-pro-type-member-init)
    for (;;) {
        auto received = co_await stream->read_some(chunk);
        if (!received) {
            if (received.error().code() == QuicStreamErrorCode::END_OF_STREAM) {
                stream->close();
                co_return response;
            }
            stream->close();
            co_return std::unexpected(received.error());
        }
        if (*received == 0) {
            const std::uint64_t stream_id = stream->id();
            stream->close();
            co_return std::unexpected(QuicStreamError::invalid_state(stream_id));
        }
        assert(response.size() <= max_response_bytes);
        if (*received > max_response_bytes - response.size()) {
            const std::uint64_t stream_id = stream->id();
            stream->close();
            co_return std::unexpected(QuicStreamError::response_too_large(stream_id));
        }
        const auto slice = std::span{chunk}.first(*received);
        response.insert(response.end(), slice.begin(), slice.end());
    }
}

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_TRANSPORT_QUIC_EXCHANGE_HPP
