#include "quic_connection.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

#include "coro/task.hpp"
#include "infrastructure/network/transport/quic_exchange.hpp"

namespace net {

coro::Task<std::expected<std::vector<std::uint8_t>, QuicStreamError>> QuicConnection::exchange_stream(
    const std::span<const std::uint8_t> request, const std::size_t max_response_bytes) {
    co_return co_await exchange_quic_stream(*this, request, max_response_bytes);
}

}  // namespace net
