//
// plugin — owned ABI event packet builders for the async plugin protocol.
//

#include "event_packet.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include <yaddnsc/sdk/driver_abi.h>

#include "infrastructure/http/types.h"

namespace plugin {

AsyncEventPacket::AsyncEventPacket(CreateKey) {
    event_.struct_size = static_cast<std::uint32_t>(sizeof(event_));
    event_.abi_major = YADDNSC_DRIVER_ABI_MAJOR;
    event_.abi_minor = YADDNSC_DRIVER_ABI_MINOR;
}

std::shared_ptr<const AsyncEventPacket> make_http_event(const std::uint64_t op_id, const http::Response& response) {
    auto packet = std::make_shared<AsyncEventPacket>(AsyncEventPacket::CreateKey{});
    packet->response_.struct_size = static_cast<std::uint32_t>(sizeof(packet->response_));
    packet->response_.status_code = static_cast<std::uint32_t>(response.status());
    packet->header_storage_.reserve(response.headers().size());
    packet->headers_.reserve(response.headers().size());
    for (const auto& [name, value] : response.headers()) {
        packet->header_storage_.emplace_back(name, value);
    }
    for (const auto& [name, value] : packet->header_storage_) {
        packet->headers_.push_back({{name.data(), name.size()}, {value.data(), value.size()}});
    }
    packet->body_ = std::string(response.text());
    packet->response_.headers = packet->headers_.empty() ? nullptr : packet->headers_.data();
    packet->response_.header_count = packet->headers_.size();
    packet->response_.body = {reinterpret_cast<const std::uint8_t*>(packet->body_.data()), packet->body_.size()};
    packet->event_.kind = YADDNSC_EVENT_HTTP_FINISHED;
    packet->event_.op_id = op_id;
    packet->event_.status = YADDNSC_STATUS_OK;
    packet->event_.response = &packet->response_;
    packet->event_.error = nullptr;
    return packet;
}

std::shared_ptr<const AsyncEventPacket> make_error_event(const std::uint64_t op_id, const yaddnsc_status status,
                                                         std::string message, const std::uint32_t retry_after_seconds) {
    auto packet = std::make_shared<AsyncEventPacket>(AsyncEventPacket::CreateKey{});
    packet->error_message_ = std::move(message);
    packet->error_.struct_size = static_cast<std::uint32_t>(sizeof(packet->error_));
    packet->error_.status = status;
    packet->error_.retry_after_seconds = retry_after_seconds;
    packet->error_.message = {packet->error_message_.data(), packet->error_message_.size()};
    packet->event_.kind = YADDNSC_EVENT_HTTP_FINISHED;
    packet->event_.op_id = op_id;
    packet->event_.status = status;
    packet->event_.response = nullptr;
    packet->event_.error = &packet->error_;
    return packet;
}

std::shared_ptr<const AsyncEventPacket> make_cancel_event() {
    auto packet = std::make_shared<AsyncEventPacket>(AsyncEventPacket::CreateKey{});
    packet->error_message_ = "update cancelled";
    packet->error_.struct_size = static_cast<std::uint32_t>(sizeof(packet->error_));
    packet->error_.status = YADDNSC_STATUS_CANCELLED;
    packet->error_.message = {packet->error_message_.data(), packet->error_message_.size()};
    packet->event_.kind = YADDNSC_EVENT_UPDATE_CANCELLED;
    packet->event_.op_id = 0;
    packet->event_.status = YADDNSC_STATUS_CANCELLED;
    packet->event_.response = nullptr;
    packet->event_.error = &packet->error_;
    return packet;
}

}  // namespace plugin
