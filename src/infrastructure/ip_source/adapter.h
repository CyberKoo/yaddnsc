//
// ip_source — the coroutine IP-source factory as an application port.
//

#ifndef YADDNSC_INFRASTRUCTURE_IP_SOURCE_ADAPTER_H
#define YADDNSC_INFRASTRUCTURE_IP_SOURCE_ADAPTER_H

#include "application/ports/ip_source.h"
#include "infrastructure/http/types.h"

namespace http {
class ConnectionPool;
}  // namespace http

namespace ipsource {

/// IpSourceAdapter — app::IpSourcePort over the coroutine IP sources.
///
/// It composes source construction and resolution without remapping recoverable
/// errors; only an unexpected implementation exception becomes Code::UNKNOWN
/// (allocation failure stays a defect). An empty candidate vector is a success.
///
/// Thread safety: resolve() is loop-thread only; sources copy the shared HTTP
/// policy and optionally borrow `pool` (which must outlive every resolve()).
class IpSourceAdapter final : public app::IpSourcePort {
public:
    explicit IpSourceAdapter(http::Options http_options, http::ConnectionPool* pool = nullptr);

    [[nodiscard]] coro::Task<std::expected<std::vector<domain::AddressCandidate>, domain::IpSourceError>> resolve(
        app::IpSourceQuery query) override;

private:
    http::Options options_;
    http::ConnectionPool* pool_{nullptr};
};

}  // namespace ipsource

#endif  // YADDNSC_INFRASTRUCTURE_IP_SOURCE_ADAPTER_H
