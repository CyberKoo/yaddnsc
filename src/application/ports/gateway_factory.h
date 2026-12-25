#ifndef YADDNSC_APPLICATION_PORTS_GATEWAY_FACTORY_H
#define YADDNSC_APPLICATION_PORTS_GATEWAY_FACTORY_H

#include <memory>

#include "application/ports/gateway.h"
#include "coro/fwd.h"

namespace app {

/// Factory port for assembling the composed driver gateway bound to the
/// run's root nursery.
class GatewayFactoryPort {
public:
    virtual ~GatewayFactoryPort() = default;

    [[nodiscard]] virtual std::unique_ptr<GatewayPort> create(coro::Nursery& bridge_nursery) = 0;
};

}  // namespace app

#endif  // YADDNSC_APPLICATION_PORTS_GATEWAY_FACTORY_H
