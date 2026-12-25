//
// plugin — owned ABI event packet builders for the async plugin protocol.
//

#ifndef YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_EVENT_PACKET_H
#define YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_EVENT_PACKET_H

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <yaddnsc/sdk/driver_abi.h>

#include "infrastructure/http/types.h"

namespace plugin {

/// Immutable owned storage for one ABI event delivered to the async protocol
/// session. Non-copyable and non-movable so internal ABI pointers remain stable.
class AsyncEventPacket {
private:
    struct CreateKey {
        explicit CreateKey() = default;
    };

public:
    explicit AsyncEventPacket(CreateKey);

    AsyncEventPacket(const AsyncEventPacket&) = delete;
    AsyncEventPacket& operator=(const AsyncEventPacket&) = delete;
    AsyncEventPacket(AsyncEventPacket&&) = delete;
    AsyncEventPacket& operator=(AsyncEventPacket&&) = delete;

    [[nodiscard]] const yaddnsc_event& event() const noexcept { return event_; }

private:
    friend std::shared_ptr<const AsyncEventPacket> make_http_event(std::uint64_t op_id, const http::Response& response);
    friend std::shared_ptr<const AsyncEventPacket> make_error_event(std::uint64_t op_id, yaddnsc_status status,
                                                                    std::string message,
                                                                    std::uint32_t retry_after_seconds);
    friend std::shared_ptr<const AsyncEventPacket> make_cancel_event();

    yaddnsc_event event_{};
    yaddnsc_http_response response_{};
    yaddnsc_error error_{};
    std::vector<std::pair<std::string, std::string>> header_storage_;
    std::vector<yaddnsc_http_header> headers_;
    std::string body_;
    std::string error_message_;
};

[[nodiscard]] std::shared_ptr<const AsyncEventPacket> make_http_event(std::uint64_t op_id,
                                                                      const http::Response& response);

[[nodiscard]] std::shared_ptr<const AsyncEventPacket> make_error_event(std::uint64_t op_id, yaddnsc_status status,
                                                                       std::string message,
                                                                       std::uint32_t retry_after_seconds = 0);

[[nodiscard]] std::shared_ptr<const AsyncEventPacket> make_cancel_event();

}  // namespace plugin

#endif  // YADDNSC_INFRASTRUCTURE_PLUGIN_ASYNC_EVENT_PACKET_H
