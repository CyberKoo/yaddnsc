//
// http — keep-alive budget and idle-deadline policy for an HTTP/1.x connection.
//

#include "session_policy.h"

#include <algorithm>
#include <chrono>

namespace http {
namespace {

[[nodiscard]] constexpr coro::TimePoint saturated_add_seconds(const coro::TimePoint now,
                                                              const std::chrono::seconds delta) noexcept {
    constexpr auto max_seconds = std::chrono::duration_cast<std::chrono::seconds>(coro::Duration::max());
    const coro::Duration elapsed = now.time_since_epoch();
    if (delta > std::chrono::seconds::zero()) {
        if (delta > max_seconds) {
            return coro::TimePoint::max();
        }
        const auto delay = std::chrono::duration_cast<coro::Duration>(delta);
        if (elapsed > coro::Duration::max() - delay) {
            return coro::TimePoint::max();
        }
        return coro::TimePoint{elapsed + delay};
    }
    return now;
}

}  // namespace

SessionPolicy::SessionPolicy(const std::chrono::seconds client_idle_timeout) noexcept
    : client_idle_timeout_(client_idle_timeout) {}

void SessionPolicy::record(const ResponseFraming& framing, const coro::TimePoint now) noexcept {
    if (framing.max.has_value()) {
        // `max` caps the requests on this connection; a repeated header must not
        // reset a budget earlier exchanges already consumed.
        remaining_ = remaining_.has_value() ? std::min(*remaining_, *framing.max) : framing.max;
    }
    if (framing.timeout.has_value()) {
        peer_deadline_ = saturated_add_seconds(now, std::chrono::seconds(*framing.timeout));
    }
    if (client_idle_timeout_.count() > 0) {
        client_deadline_ = saturated_add_seconds(now, client_idle_timeout_);
    } else {
        client_deadline_.reset();
    }
    if (remaining_.has_value() && *remaining_ > 0) {
        --*remaining_;
    }
}

bool SessionPolicy::reusable(const ResponseFraming& framing, const bool request_closes) const noexcept {
    if (request_closes || framing.connection_close || !framing.self_delimiting) {
        return false;
    }
    if (framing.version != HttpVersion::V1_1 && !framing.keep_alive) {
        return false;
    }
    return !remaining_.has_value() || *remaining_ > 0;
}

std::optional<coro::TimePoint> SessionPolicy::deadline() const noexcept {
    if (peer_deadline_.has_value() && client_deadline_.has_value()) {
        return std::min(*peer_deadline_, *client_deadline_);
    }
    return peer_deadline_.has_value() ? peer_deadline_ : client_deadline_;
}

bool SessionPolicy::expired(const coro::TimePoint now) const noexcept {
    const auto effective = deadline();
    return effective.has_value() && now >= *effective;
}

void SessionPolicy::reset() noexcept {
    remaining_.reset();
    peer_deadline_.reset();
    client_deadline_.reset();
}

}  // namespace http
