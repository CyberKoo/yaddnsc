//
// net — QUIC stream registry implementation.
//

#include "stream_registry.h"

#include <cassert>
#include <exception>
#include <ranges>
#include <utility>

namespace net::quic::detail {

void StreamRegistry::attach_stream(const std::uint64_t id, ManagedStream& stream) {
    const bool inserted = streams_.emplace(id, &stream).second;
    assert(inserted && "duplicate QUIC stream id registered");
    if (!inserted) {
        std::terminate();
    }
    ++live_streams_;
}

void StreamRegistry::unregister_stream(const std::uint64_t id, const ManagedStream& stream) noexcept {
    const auto it = streams_.find(id);
    if (it != streams_.end() && it->second == &stream) {
        streams_.erase(it);
    }
}

void StreamRegistry::on_stream_destroyed() noexcept {
    assert(live_streams_ > 0);
    --live_streams_;
}

bool StreamRegistry::release_stale_failed_stream() noexcept {
    assert(stale_failed_streams_ > 0);
    --stale_failed_streams_;
    return stale_failed_streams_ == 0;
}

void StreamRegistry::notify_connection_failed(const std::optional<std::uint64_t> app_error_code) noexcept {
    for (ManagedStream* stream : streams_ | std::views::values) {
        stream->on_connection_failed(app_error_code);
    }
}

void StreamRegistry::teardown_all(const std::optional<std::uint64_t> app_error_code,
                                  const bool mark_stale_failed) noexcept {
    std::unordered_map<std::uint64_t, ManagedStream*> active_streams;
    active_streams.swap(streams_);
    for (ManagedStream* stream : active_streams | std::views::values) {
        if (stream->on_connection_teardown(app_error_code, mark_stale_failed)) {
            ++stale_failed_streams_;
        }
    }
}

}  // namespace net::quic::detail
