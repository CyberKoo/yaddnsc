#ifndef YADDNSC_APPLICATION_PORTS_LOG_LEVEL_H
#define YADDNSC_APPLICATION_PORTS_LOG_LEVEL_H

namespace app {

/// Log severity levels, ordered by verbosity (trace is the most verbose).
enum class LogLevel {
    TRACE,
    DEBUG,
    INFO,
    WARN,
    ERROR,
    CRITICAL,
};

}  // namespace app

#endif  // YADDNSC_APPLICATION_PORTS_LOG_LEVEL_H
