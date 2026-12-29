//
// net — active and stale-failed stream bookkeeping for OpenSslQuicConnection.
//

#ifndef YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_STREAM_REGISTRY_H
#define YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_STREAM_REGISTRY_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>

#include "config_cmake.h"

namespace net {

#if YADDNSC_HAS_QUIC

class OpenSslQuicConnection;

namespace quic::detail {

/// Restricts stream construction to `OpenSslQuicConnection::wrap_stream()`.
class StreamPasskey {
    friend class net::OpenSslQuicConnection;
    StreamPasskey() noexcept = default;
};

/// Minimal lifecycle callback contract implemented privately by concrete streams
/// registered in `StreamRegistry`, keeping the registry decoupled from `stream.h`.
class ManagedStream {
public:
    virtual ~ManagedStream() = default;

    ManagedStream(const ManagedStream&) = delete;
    ManagedStream& operator=(const ManagedStream&) = delete;
    ManagedStream(ManagedStream&&) = delete;
    ManagedStream& operator=(ManagedStream&&) = delete;

    virtual void on_connection_failed(std::optional<std::uint64_t> app_error_code) noexcept = 0;

    /// Release any stream-owned transport handle tied to the parent connection
    /// and return true if this stream counts as stale-failed for reconnect gating.
    [[nodiscard]] virtual bool on_connection_teardown(std::optional<std::uint64_t> app_error_code,
                                                      bool mark_stale_failed) noexcept = 0;

protected:
    ManagedStream() = default;
};

/// Tracks live, registered, and stale-failed stream instances owned by callers
/// of one `OpenSslQuicConnection`.
///
/// `live_streams_` counts stream objects from `attach_stream()` until
/// `on_stream_destroyed()`, independently of `streams_.size()` (`active_count()`).
/// Callers (`OpenSslQuicStream` / `OpenSslQuicConnection`) keep
/// `StreamState::binding_` synchronized with `attach_stream()`,
/// `teardown_all()`, `unregister_stream()`, and `release_stale_failed_stream()`.
class StreamRegistry {
public:
    StreamRegistry() = default;

    /// Atomically register @p stream under @p id and increment `live_streams_`
    /// only if insertion succeeds (strong exception safety). Requires @p id not
    /// to be currently registered; violating this asserts in Debug and calls
    /// `std::terminate()` in production.
    void attach_stream(std::uint64_t id, ManagedStream& stream);

    void unregister_stream(std::uint64_t id, const ManagedStream& stream) noexcept;

    void on_stream_destroyed() noexcept;

    /// Decrement `stale_failed_streams_` and return true when it reaches zero.
    [[nodiscard]] bool release_stale_failed_stream() noexcept;

    void notify_connection_failed(std::optional<std::uint64_t> app_error_code) noexcept;
    void teardown_all(std::optional<std::uint64_t> app_error_code, bool mark_stale_failed) noexcept;

    [[nodiscard]] std::size_t active_count() const noexcept { return streams_.size(); }

    [[nodiscard]] std::size_t live_count() const noexcept { return live_streams_; }

    [[nodiscard]] std::size_t stale_failed_count() const noexcept { return stale_failed_streams_; }

    [[nodiscard]] bool has_active_or_stale_streams() const noexcept {
        return !streams_.empty() || stale_failed_streams_ > 0;
    }

private:
    std::size_t live_streams_{0};
    std::size_t stale_failed_streams_{0};
    std::unordered_map<std::uint64_t, ManagedStream*> streams_;
};

}  // namespace quic::detail

#endif  // YADDNSC_HAS_QUIC

}  // namespace net

#endif  // YADDNSC_INFRASTRUCTURE_NETWORK_QUIC_DETAIL_STREAM_REGISTRY_H
