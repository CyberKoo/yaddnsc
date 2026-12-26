#ifndef YADDNSC_COMPOSITION_SHARED_GATEWAY_HOST_HPP
#define YADDNSC_COMPOSITION_SHARED_GATEWAY_HOST_HPP

#include <cassert>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>

#include <concepts>

#include "composition/shared/driver_assembly.h"
#include "coro/host.h"
#include "coro/nursery.hpp"
#include "coro/run.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "infrastructure/http/types.h"
#include "infrastructure/plugin/driver_gateway.h"

namespace coro {
class Loop;
}  // namespace coro

namespace logging {
class ExternalLogger;
}  // namespace logging

namespace plugin {
class DriverCatalog;
}  // namespace plugin

namespace composition::detail {

namespace gateway_detail {

template<typename T>
struct GatewayTaskResult {
    static constexpr bool IS_TASK = false;
};

template<typename T>
struct GatewayTaskResult<coro::Task<T>> {
    static constexpr bool IS_TASK = true;
    using Type = T;
};

template<typename Fn>
using GatewayTaskValue = typename GatewayTaskResult<std::invoke_result_t<Fn&, plugin::DriverGateway&>>::Type;

template<typename Fn>
auto run_gateway_session(coro::Loop& loop, const plugin::DriverCatalog& catalog, const logging::ExternalLogger& logger,
                         const http::Options& http_options, Fn&& fn) -> GatewayTaskValue<Fn> {
    using Result = GatewayTaskValue<Fn>;
    // Keep DriverGateway on this frame outside coro::run so it is constructed
    // in place without a heap allocation and destroyed only after the root
    // nursery and offload workers have fully drained.
    std::optional<plugin::DriverGateway> gateway;
    if constexpr (std::is_void_v<Result>) {
        coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                      gateway.emplace(catalog, logger, coro::loop_poster(loop), coro::nursery_token(root),
                                      make_gateway_options(http_options));
                      co_await std::invoke(fn, *gateway);
                      root.cancel();
                  }));
    } else {
        std::optional<Result> result;
        coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                      gateway.emplace(catalog, logger, coro::loop_poster(loop), coro::nursery_token(root),
                                      make_gateway_options(http_options));
                      result.emplace(co_await std::invoke(fn, *gateway));
                      root.cancel();
                  }));
        assert(result.has_value());
        return std::move(*result);
    }
}

}  // namespace gateway_detail

template<typename Fn>
concept GatewaySessionFn =
    std::invocable<Fn&, plugin::DriverGateway&> &&
    gateway_detail::GatewayTaskResult<std::invoke_result_t<Fn&, plugin::DriverGateway&>>::IS_TASK;

/// Run a coroutine session backed by a composition-owned DriverGateway.
///
/// The root nursery keeps `DriverGateway` alive through every background plugin
/// cycle, uses FAIL_FAST defect propagation, and cancels lingering plugin work
/// as soon as `fn` completes so daemon `run` and one-shot `config test` share
/// identical gateway lifecycle and drain semantics.
template<GatewaySessionFn Fn>
    requires std::is_void_v<gateway_detail::GatewayTaskValue<Fn>>
void run_with_driver_gateway(coro::Loop& loop, const plugin::DriverCatalog& catalog,
                             const logging::ExternalLogger& logger, const http::Options& http_options, Fn&& fn) {
    gateway_detail::run_gateway_session(loop, catalog, logger, http_options, std::forward<Fn>(fn));
}

/// Value-returning overload: forwards the result of `fn` once the gateway
/// session and its background plugin work have drained cleanly.
template<GatewaySessionFn Fn>
    requires(!std::is_void_v<gateway_detail::GatewayTaskValue<Fn>>)
[[nodiscard]] gateway_detail::GatewayTaskValue<Fn> run_with_driver_gateway(coro::Loop& loop,
                                                                           const plugin::DriverCatalog& catalog,
                                                                           const logging::ExternalLogger& logger,
                                                                           const http::Options& http_options, Fn&& fn) {
    return gateway_detail::run_gateway_session(loop, catalog, logger, http_options, std::forward<Fn>(fn));
}

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_GATEWAY_HOST_HPP
