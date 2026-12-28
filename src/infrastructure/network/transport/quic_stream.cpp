#include "quic_stream.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include "coro/checkpoint.hpp"
#include "coro/task.hpp"

namespace net {

coro::Task<std::expected<void, QuicStreamError>> QuicStream::read_exact(std::span<std::uint8_t> buffer) {
    co_await coro::checkpoint();
    while (!buffer.empty()) {
        auto received = co_await read_some(buffer);
        if (!received) {
            co_return std::unexpected(received.error());
        }
        if (*received == 0) {
            co_return std::unexpected(QuicStreamError::invalid_state(id()));
        }
        buffer = buffer.subspan(*received);
    }
    co_return {};
}

coro::Task<std::expected<void, QuicStreamError>> QuicStream::send_all(std::span<const std::uint8_t> data) {
    co_await coro::checkpoint();
    while (!data.empty()) {
        auto sent = co_await send_some(data);
        if (!sent) {
            co_return std::unexpected(sent.error());
        }
        if (*sent == 0) {
            co_return std::unexpected(QuicStreamError::invalid_state(id()));
        }
        data = data.subspan(*sent);
    }
    co_return {};
}

coro::Task<std::expected<void, QuicStreamError>> QuicStream::send_all_and_finish(
    const std::span<const std::uint8_t> data) {
    if (auto sent = co_await send_all(data); !sent) {
        co_return std::unexpected(sent.error());
    }
    co_return co_await finish();
}

}  // namespace net
