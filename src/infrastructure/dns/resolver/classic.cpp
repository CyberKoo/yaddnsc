//
// dns — classic resolver.
//

#include "classic.h"

#include <expected>
#include <span>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include "coro/task.hpp"
#include "domain/error/dns_error_info.h"
#include "infrastructure/dns/bootstrap/exchange.h"
#include "infrastructure/dns/codec/query_util.hpp"
#include "infrastructure/dns/codec/util.hpp"
#include "infrastructure/logging/level_enabled.h"

namespace dns {

coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> ClassicResolver::query(
    std::string host, const domain::RecordKind kind) {
    SPDLOG_TRACE(R"(Resolver #{} DNS lookup for "{}")", id(), host);

    const auto record_type = dns::Util::type_to_record_type(kind);
    if (logging::level_enabled(spdlog::level::trace)) {
        SPDLOG_TRACE(R"(Resolver #{} Resolving "{}" (type {}) via {}:{})", id(), host,
                     static_cast<std::uint16_t>(record_type), server_.to_string(), port_);
    }

    auto query_bytes = dns::try_build_query(host, record_type);
    if (!query_bytes) {
        co_return std::unexpected(std::move(query_bytes.error()));
    }

    co_return co_await detail::query_classic(server_, port_, *query_bytes, policy_);
}

}  // namespace dns
