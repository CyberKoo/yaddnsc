//
// logging — the asynchronous log pipeline.
//
// Logging is ordinary off-loop work. One bounded queue plus one background
// drain thread — the third system thread, after the loop and the offload
// pool — carries every record off the loop, so a log call never blocks on a
// file/console write. Overflow drops a record (the incoming one where spdlog
// offers discard_new, otherwise the oldest queued) and bumps the pool's drop
// counters; the count is reported at shutdown.
//

#ifndef YADDNSC_INFRASTRUCTURE_LOGGING_ASYNC_LOGGING_H
#define YADDNSC_INFRASTRUCTURE_LOGGING_ASYNC_LOGGING_H

namespace logging {

/// Install the process-wide asynchronous pipeline.
///
/// Initializes the spdlog thread pool and replaces the default logger — which
/// both the app::LoggerPort facade (via SpdlogLogger) and every direct SPDLOG_* call site
/// resolve through — with an async_logger over the same sinks, level and
/// pattern. The overflow policy drops a record when the queue is full
/// (`discard_new`, or `overrun_oldest` on spdlog < 1.15) and increments the
/// pool's drop counters.
void initialize();

/// Drain the pipeline and report dropped records, then release it.
///
/// Writes a WARN carrying the pool's combined drop count (discard plus overrun
/// counters) directly to the sinks when it is non-zero and WARN is enabled — a
/// queued WARN could itself be discarded while a backlog is still draining —
/// then shuts spdlog down, which flushes every logger and joins the drain
/// thread after the queue is emptied — so even a fatal record enqueued at the
/// top-level boundary is written before this returns. Never throws.
void shutdown() noexcept;

/// RAII owner of the asynchronous logging pipeline lifecycle.
///
/// Construction installs the async pipeline via initialize(); destruction drains
/// and tears it down via shutdown(). Prefer Session over calling initialize()
/// and shutdown() manually so every exit path drains cleanly.
class Session {
public:
    Session() { initialize(); }

    ~Session() noexcept { shutdown(); }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;
};

}  // namespace logging

#endif  // YADDNSC_INFRASTRUCTURE_LOGGING_ASYNC_LOGGING_H
