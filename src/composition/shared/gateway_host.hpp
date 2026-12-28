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

namespace http {
class ConnectionPool;
}  // namespace http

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
                         const http::Options& http_options, http::ConnectionPool* http_pool, Fn&& fn)
    -> GatewayTaskValue<Fn> {
    using Result = GatewayTaskValue<Fn>;

    struct EmptyResult {};

    // Keep DriverGateway on this frame outside coro::run so it is constructed
    // in place without a heap allocation and destroyed only after the root
    // nursery and offload workers have fully drained.
    std::optional<plugin::DriverGateway> gateway;
    [[maybe_unused]] std::conditional_t<std::is_void_v<Result>, EmptyResult, std::optional<Result>> result;
    coro::run(loop, coro::with_nursery([&](coro::Nursery& root) -> coro::Task<void> {
                  gateway.emplace(catalog, logger, coro::loop_poster(loop), coro::nursery_token(root),
                                  make_gateway_options(http_options, http_pool));
                  if constexpr (std::is_void_v<Result>) {
                      co_await std::invoke(fn, *gateway);
                  } else {
                      result.emplace(co_await std::invoke(fn, *gateway));
                  }
                  root.cancel();
              }));
    if constexpr (!std::is_void_v<Result>) {
        assert(result.has_value());
        return std::move(*result);
    }
}

}  // namespace gateway_detail

template<typename Fn>
concept GatewaySessionFn =
    std::invocable<Fn&, plugin::DriverGateway&> &&
    gateway_detail::GatewayTaskResult<std::invoke_result_t<Fn&, plugin::DriverGateway&>>::IS_TASK;

/// Run a coroutine session backed by a composition-owned DriverGateway borrowing
/// `http_pool`.
template<GatewaySessionFn Fn>
    requires std::is_void_v<gateway_detail::GatewayTaskValue<Fn>>
void run_with_driver_gateway(coro::Loop& loop, const plugin::DriverCatalog& catalog,
                             const logging::ExternalLogger& logger, const http::Options& http_options,
                             http::ConnectionPool* http_pool, Fn&& fn) {
    gateway_detail::run_gateway_session(loop, catalog, logger, http_options, http_pool, std::forward<Fn>(fn));
}

/// Value-returning overload borrowing `http_pool`.
template<GatewaySessionFn Fn>
    requires(!std::is_void_v<gateway_detail::GatewayTaskValue<Fn>>)
[[nodiscard]] gateway_detail::GatewayTaskValue<Fn> run_with_driver_gateway(coro::Loop& loop,
                                                                           const plugin::DriverCatalog& catalog,
                                                                           const logging::ExternalLogger& logger,
                                                                           const http::Options& http_options,
                                                                           http::ConnectionPool* http_pool, Fn&& fn) {
    return gateway_detail::run_gateway_session(loop, catalog, logger, http_options, http_pool, std::forward<Fn>(fn));
}

/// Run a coroutine session backed by a composition-owned DriverGateway without
/// connection pooling.
template<GatewaySessionFn Fn>
    requires std::is_void_v<gateway_detail::GatewayTaskValue<Fn>>
void run_with_driver_gateway(coro::Loop& loop, const plugin::DriverCatalog& catalog,
                             const logging::ExternalLogger& logger, const http::Options& http_options, Fn&& fn) {
    gateway_detail::run_gateway_session(loop, catalog, logger, http_options, nullptr, std::forward<Fn>(fn));
}

/// Value-returning overload without connection pooling.
template<GatewaySessionFn Fn>
    requires(!std::is_void_v<gateway_detail::GatewayTaskValue<Fn>>)
[[nodiscard]] gateway_detail::GatewayTaskValue<Fn> run_with_driver_gateway(coro::Loop& loop,
                                                                           const plugin::DriverCatalog& catalog,
                                                                           const logging::ExternalLogger& logger,
                                                                           const http::Options& http_options, Fn&& fn) {
    return gateway_detail::run_gateway_session(loop, catalog, logger, http_options, nullptr, std::forward<Fn>(fn));
}

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_GATEWAY_HOST_HPP
