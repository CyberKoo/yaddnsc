#include "traced_loop.h"

#include <spdlog/spdlog.h>

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
#include <source_location>
#include <string_view>
#endif

#include "coro/loop.h"

namespace {

/// Loop trace diagnostics ride the same compile-time gate as the rest of the
/// trace logging (YADDNSC_ENABLE_TRACE): when traces are compiled out the sink
/// stays null and every loop trace site costs one null check. When compiled
/// in, the runtime level filter (--log-level) applies inside spdlog as usual.
void install_loop_trace_sink(coro::Loop& loop) {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
    loop.set_trace_sink(
        [](void*, std::string_view message, const std::source_location& where) noexcept {
            try {
                spdlog::default_logger_raw()->log(
                    spdlog::source_loc{where.file_name(), static_cast<int>(where.line()), where.function_name()},
                    spdlog::level::trace, "{}", message);
            } catch (...) {
                // A diagnostic callback must not propagate into the loop.
            }
        },
        nullptr);
#else
    static_cast<void>(loop);
#endif
}

}  // namespace

namespace composition::detail {

TracedLoop::TracedLoop(const ProcessLogging&) {
    install_loop_trace_sink(loop_);
}

}  // namespace composition::detail
