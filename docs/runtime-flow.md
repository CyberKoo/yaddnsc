# Runtime flow

The business update cycle, described at the level of tasks and mechanisms; the code is the record of its implementation. Structural boundaries are in [architecture.md](architecture.md); the concurrency contracts behind them in [concurrency.md](concurrency.md).

```text
argv
  |
  v
startup (main thread, before any coroutine exists)
  config load and validation, plugin loading, resolver bootstrap,
  trust material, environment checks
  |
  v
loop
  |
  +-- root scope (fail-fast; owns the driver gateway and plugin cycle drain)
        +-- session scope (fail-fast)
              +-- stop watcher — awaits the process stop request and cancels the session
              +-- startup validation of every record's driver parameters
              +-- work group (fail-fast; non-allocation cycle defects are isolated inside each subdomain task)
                    +-- one long-lived task per subdomain
                          +-- update cycle: acquire address -> read current record
                                -> decide -> push provider update
```

- **Startup** runs entirely on the main thread before the loop starts, so blocking one-shot work (file I/O, plugin loading, trust material) never touches the loop. Each blocking startup step checks the stop latch after completing, so a graceful stop still lands between steps.
- **Per-subdomain defect isolation with fail-fast OOM.** Non-allocation defects inside a cycle are isolated and retried inside each subdomain task so one failing subdomain does not take its siblings down, while `std::bad_alloc` propagates fail-fast through the work group to cancel siblings and abort the run. A defect at the root likewise cancels the run. The loop reports an outcome and the command maps it to an exit status: a stop request is the normal exit, while a rejected configuration and the unexpected end of all update tasks are failures.
- **Startup validation.** Every record's driver parameters are checked through the plugin's validation entry before any update task starts, under a per-record budget, with identical records validated once. A driver that rejects its parameters fails startup. A driver without a validation entry is warned about and skipped under `run` — refusing to start would break a configuration that updates correctly — but fails `config test`, whose whole purpose is answering "is this configuration good?".
- **Stop** is a single latched facility. The first stop request begins a graceful drain — in-flight plugin work finishes before the loop returns; a second request terminates the process immediately. Normal shutdown drains submitted workers and pending logs; forced termination may lose queued diagnostics but never waits for them.
- **Diagnostic commands** run on the same runtime with a short-lived loop of their own, bounded by their own deadlines.

## The update cycle

Each subdomain is one long-lived task that sleeps, updates and repeats, carrying only its pacing state. A cycle acquires the local address, reads the current DNS record, decides whether a change is needed, and pushes the provider update through the driver.

- **Fail-open decision.** A lookup error does not suppress the provider update — pushing an unchanged record is harmless, skipping a changed one is not. Skipping the update requires a definitive match.
- **Resolver strategy.** The resolver sequences or races its configured backends, fails over on operational errors, and treats negative answers as definitive; one endpoint's diagnosis never hides a sibling's operational failure, and only whole-query operational failures are retried.
- **Pacing and retry.** Each cycle is bounded by its own budget, with shorter budgets around the IP source and DNS read so a stalled source or dead resolver surfaces quickly. Consecutive upstream failures back off exponentially up to a one-hour cap; a provider-supplied retry hint overrides the delay up to the same cap (larger hints are clamped and logged), and a forced update stays due until it actually publishes.
- **A non-allocation defect inside a cycle is logged and retried** with exponential backoff anchored at the failure time; it never retires the subdomain task. Allocation failure (`std::bad_alloc`) is fail-fast: it escapes the subdomain task and cancels the run so an external supervisor can restart the process cleanly.

## Driver cycle delivery

Every update or validation session has one delivery owner. Its phases are:

```text
Created -> Running -> Completing or Cancelling -> Draining
        -> Publishing -> AwaitingSubscriberRelease -> Done
```

The cycle runner alone advances these phases. A protocol session produces an ordinary result, reports plugin-originated cancellation, or lets a host defect escape; it does not write the runner's result or subscriber state. Caller cancellation abandons the wait, not the actual cleanup: the session's worker and HTTP resources are drained before the result becomes visible. The first host defect is preserved, and an unconsumed defect is rethrown to the root error boundary after the caller has left.

Synchronous sessions join their worker and bridge nursery inside the session. Asynchronous sessions keep protocol ownership in one coroutine and HTTP ownership in a loop-thread pump bound to the session's nursery. Commands are applied synchronously to the pump; immutable completion events come back asynchronously. This preserves cancellation during a joined ABI step without allowing step and HTTP coroutines to mutate one shared resource bag.

## Resource ownership and teardown order

Process resources are constructed strictly from outer tier to inner tier and destroyed in the exact reverse order, so no thread, coroutine, or plugin callback ever observes a destroyed dependency:

| Tier | Scope | Resources | Teardown guarantee |
|------|-------|-----------|--------------------|
| 0 — Process guards | Daemon / diagnostic entry | Stop signal handlers, then asynchronous logging pipeline | Offload workers and the loop exit before the logging drain thread joins; previous signal dispositions are restored only after the drain thread joins |
| 1 — Startup assets | Main thread before loop | Validated configuration, loaded driver catalog (`.so` handles), shared trust context, HTTP options, DNS dispatcher | Outlive the event loop and every plugin session, so shared libraries are never unloaded while any worker thread or session is still running |
| 2 — Runtime engine | Main thread enclosing session | Port adapters (`SpdlogLogger`, IP source, stop-signal adapter), then the stack-owned event loop | The event loop destroys first among Tier 2 resources, joining offload workers before any port adapter, resolver, or driver library is torn down |
| 3 — Active session | `coro::run` + root nursery | Stack-owned driver gateway, session nursery (`watch_stop` + startup validation), fail-fast work nursery (`subdomain_task`s) | The root nursery cancels and drains all child tasks and plugin cycles, and `coro::run` drains submitted workers before the driver gateway is destroyed |
