//
// logging — the asynchronous log pipeline (implementation).
//

#include "async_logging.h"

#include <cstddef>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <spdlog/async.h>
#include <spdlog/sinks/sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>

#include "support/fmt.hpp"

#include "logging_pattern.h"

namespace logging {
namespace {

[[nodiscard]] bool is_stdout_console_sink(const spdlog::sinks::sink* sink) noexcept {
    return dynamic_cast<const spdlog::sinks::stdout_color_sink_mt*>(sink) != nullptr ||
           dynamic_cast<const spdlog::sinks::stdout_color_sink_st*>(sink) != nullptr ||
           dynamic_cast<const spdlog::sinks::stdout_sink_mt*>(sink) != nullptr ||
           dynamic_cast<const spdlog::sinks::stdout_sink_st*>(sink) != nullptr;
}

/// Bounded queue size: large enough for a startup burst (plugin logs, DNS
/// debug) well above the steady-state rate. A full queue must not block the
/// loop, so the overflow policy drops records instead of waiting; their count
/// is reported at shutdown.
constexpr std::size_t LOG_QUEUE_CAPACITY = 8192;

/// Overflow policy: discard_new drops the incoming record and accumulates the
/// pool's discard counter, but exists only since spdlog 1.15; older releases
/// offer only one non-blocking policy, overrun_oldest, which drops the oldest
/// queued record onto the overrun counter. shutdown() reads whichever
/// counters the version provides.
#if SPDLOG_VERSION >= 11500
constexpr auto OVERFLOW_POLICY = spdlog::async_overflow_policy::discard_new;
#else
constexpr auto OVERFLOW_POLICY = spdlog::async_overflow_policy::overrun_oldest;
#endif

/// One drain thread. Logging is low-rate and its ordering is irrelevant, so a
/// single worker cannot become a bottleneck; this is the third system thread
/// (loop, offload pool, log drain).
constexpr std::size_t LOG_DRAIN_THREADS = 1;

}  // namespace

void initialize() {
    // Preserve any non-console sink installed before initialize() (e.g. test
    // capture sinks), but replace spdlog's built-in stdout console sink with
    // stderr so diagnostic logs never mix with user-facing CLI stdout output.
    const auto existing = spdlog::default_logger();
    std::string logger_name;
    std::vector<spdlog::sink_ptr> sinks;
    auto level = spdlog::level::info;
    auto flush_level = spdlog::level::off;
    if (existing != nullptr) {
        logger_name = existing->name();
        level = existing->level();
        flush_level = existing->flush_level();
        sinks.reserve(existing->sinks().size());
        for (const auto& sink : existing->sinks()) {
            if (is_stdout_console_sink(sink.get())) {
                sinks.push_back(std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
            } else {
                sinks.push_back(sink);
            }
        }
    }
    if (sinks.empty()) {
        sinks.push_back(std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
    }

    spdlog::init_thread_pool(LOG_QUEUE_CAPACITY, LOG_DRAIN_THREADS);
    auto async = std::make_shared<spdlog::async_logger>(std::move(logger_name), std::make_move_iterator(sinks.begin()),
                                                        std::make_move_iterator(sinks.end()), spdlog::thread_pool(),
                                                        OVERFLOW_POLICY);
    async->set_level(level);
    async->flush_on(flush_level);

    // set_default_logger also registers it under the same name, so later
    // global spdlog::set_level/set_pattern calls (-d run, config test -q) reach
    // it, and the pattern below applies.
    spdlog::set_default_logger(std::move(async));
    spdlog::set_pattern(std::string{YADDNSC_LOGGING_PATTERN});
}

void shutdown() noexcept {
    try {
        // Read the drop counters through a short-lived handle: keeping a
        // shared_ptr to the pool alive past spdlog::shutdown() would leave the
        // registry's reset as a no-op, and the pool's destructor — which posts
        // the terminate message and joins the drain thread — would never run.
        // discard_new records land on the discard counter, overrun_oldest on
        // the overrun counter; the discard counter exists only since spdlog
        // 1.15, alongside the policy.
        std::size_t dropped = 0;
        {
            const auto pool = spdlog::thread_pool();
            if (pool != nullptr) {
                dropped = pool->overrun_counter();
#if SPDLOG_VERSION >= 11500
                dropped += pool->discard_counter();
#endif
            }
        }
        if (dropped > 0) {
            // Write the warning straight to the sinks when WARN is enabled: the
            // queue may still be draining a backlog, and a queued WARN could
            // itself be discarded by the very overflow it reports.
            const auto logger = spdlog::default_logger();
            if (logger != nullptr && logger->should_log(spdlog::level::warn)) {
                const std::string text = fmt::format("Log queue overflowed: {} record(s) discarded", dropped);
                const spdlog::details::log_msg record(spdlog::source_loc{}, logger->name(), spdlog::level::warn,
                                                      std::string_view{text});
                for (const auto& sink : logger->sinks()) {
                    sink->log(record);
                }
            }
        }
        // spdlog::shutdown drops every logger and resets the thread pool; the
        // pool's destructor drains the remaining queue and joins the drain
        // thread, so everything enqueued (including a fatal record) is written
        // before this returns.
        spdlog::shutdown();
        // Leave a synchronous stderr fallback behind: the default logger is
        // null after shutdown, and any late SPDLOG_* call (the drain tail is
        // still unwinding) would otherwise dereference it.
        spdlog::set_default_logger(spdlog::stderr_color_mt("tail"));
        spdlog::set_pattern(std::string{YADDNSC_LOGGING_PATTERN});
    } catch (...) {
        // Shutdown must never terminate the process, and there is nothing left
        // to report to.
    }
}

}  // namespace logging
