// Coroutine runtime — public time values, without a clock object.
#ifndef YADDNSC_CORO_TIME_H
#define YADDNSC_CORO_TIME_H

#include <chrono>

namespace coro {

/// Time point on the loop's monotonic clock; deadlines in the runtime are
/// expressed in this type.
using TimePoint = std::chrono::steady_clock::time_point;

/// Duration on the loop's monotonic clock; delays in the runtime are
/// expressed in this type.
using Duration = std::chrono::steady_clock::duration;
}  // namespace coro

#endif  // YADDNSC_CORO_TIME_H
