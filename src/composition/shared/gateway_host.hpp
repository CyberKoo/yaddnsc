#ifndef YADDNSC_COMPOSITION_SHARED_GATEWAY_HOST_HPP
#define YADDNSC_COMPOSITION_SHARED_GATEWAY_HOST_HPP

#include <functional>
#include <memory>

#include <concepts>

#include "composition/shared/assembly.h"
#include "coro/nursery.hpp"
#include "coro/run.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "infrastructure/http/types.h"
#include "infrastructure/plugin/driver_gateway.h"

namespace plugin {
class DriverCatalog;
}

namespace coro {
class Loop;
}  // namespace coro

namespace logging {
class ExternalLogger;
}  // namespace logging

namespace composition::detail {

/// Run a coroutine session backed by a composition-owned DriverGateway.
///
/// The root nursery keeps `DriverGateway` alive through every background plugin
/// cycle, uses FAIL_FAST defect propagation, and cancels lingering plugin work
/// as soon as `fn` completes so daemon `run` and one-shot `config test` share
/// identical gateway lifecycle and drain semantics.
template<typename Fn>
    requires requires(Fn& fn, plugin::DriverGateway& gateway) {
        { std::invoke(fn, gateway) } -> std::same_as<coro::Task<void>>;
    }
void run_with_driver_gateway(coro::Loop& loop, const plugin::DriverCatalog& catalog,
                             const logging::ExternalLogger& logger, const http::Options& http_options, Fn&& fn) {
    coro::run(loop, coro::with_nursery(
                        std::unique_ptr<plugin::DriverGateway>{},
                        [&](coro::Nursery& root, std::unique_ptr<plugin::DriverGateway>& gateway) -> coro::Task<void> {
                            gateway = make_driver_gateway(catalog, logger, loop, root, http_options);
                            co_await std::invoke(fn, *gateway);
                            root.cancel();
                        }));
}

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_GATEWAY_HOST_HPP
