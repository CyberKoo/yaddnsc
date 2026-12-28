//
// ip_source — the coroutine IP-source factory as an application port
// (implementation).
//

#include "adapter.h"

#include <exception>  // IWYU pragma: keep — std::exception is caught below
#include <expected>
#include <new>
#include <string>
#include <utility>

#include "coro/cancelled.h"
#include "coro/task.hpp"
#include "domain/config/ip_source_kind.h"
#include "domain/dns/record_kind.h"
#include "domain/error/error.h"
#include "domain/network/address_family.h"
#include "infrastructure/ip_source/detail/http.h"
#include "infrastructure/ip_source/detail/iface.h"
#include "infrastructure/ip_source/detail/mdns.h"

namespace ipsource {

namespace {

/// Address family implied by the record type (A → IPv4, AAAA → IPv6).
[[nodiscard]] constexpr domain::AddressFamily type_to_family(domain::RecordKind type) noexcept {
    switch (type) {
        case domain::RecordKind::A:
            return domain::AddressFamily::IPV4;
        case domain::RecordKind::AAAA:
            return domain::AddressFamily::IPV6;
        default:
            return domain::AddressFamily::UNSPECIFIED;
    }
}

}  // namespace

IpSourceAdapter::IpSourceAdapter(http::Options http_options, http::ConnectionPool* pool)
    : options_(std::move(http_options)), pool_(pool) {}

coro::Task<std::expected<std::vector<domain::AddressCandidate>, domain::IpSourceError>> IpSourceAdapter::resolve(
    app::IpSourceQuery query) {
    try {
        const auto family = type_to_family(query.record_kind);
        switch (query.source_kind) {
            case domain::IpSource::INTERFACE: {
                InterfaceIpSource source{std::move(query.interface), family};
                co_return co_await source.resolve();
            }
            case domain::IpSource::HTTP: {
                HttpIpSource source{std::move(query.param), family, std::move(query.interface), options_, pool_};
                co_return co_await source.resolve();
            }
            case domain::IpSource::MDNS: {
                MdnsIpSource source{std::move(query.param), query.record_kind, std::move(query.interface)};
                co_return co_await source.resolve();
            }
        }
        co_return std::unexpected(
            domain::IpSourceError{domain::IpSourceError::Code::UNKNOWN, "unknown IP source kind"});
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const coro::Cancelled&) {
        throw;
    } catch (const std::exception& error) {
        co_return std::unexpected(domain::IpSourceError{domain::IpSourceError::Code::UNKNOWN, error.what()});
    } catch (...) {
        co_return std::unexpected(
            domain::IpSourceError{domain::IpSourceError::Code::UNKNOWN, "unknown non-standard exception"});
    }
}

}  // namespace ipsource
