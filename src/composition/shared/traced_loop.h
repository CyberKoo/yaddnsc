#ifndef YADDNSC_COMPOSITION_SHARED_TRACED_LOOP_H
#define YADDNSC_COMPOSITION_SHARED_TRACED_LOOP_H

#include "coro/loop.h"

namespace composition::detail {

class ProcessLogging;

/// Stack-owned `coro::Loop` with trace diagnostics already wired to the central
/// logging backend. Requiring a `const ProcessLogging&` witness enforces at
/// compile time that the logging pipeline outlives the loop.
class TracedLoop {
public:
    explicit TracedLoop(const ProcessLogging& logging);
    ~TracedLoop() noexcept = default;

    TracedLoop(const TracedLoop&) = delete;
    TracedLoop& operator=(const TracedLoop&) = delete;
    TracedLoop(TracedLoop&&) = delete;
    TracedLoop& operator=(TracedLoop&&) = delete;

    [[nodiscard]] coro::Loop& get() noexcept { return loop_; }

private:
    coro::Loop loop_;
};

}  // namespace composition::detail

#endif  // YADDNSC_COMPOSITION_SHARED_TRACED_LOOP_H
