# Concurrency & I/O model

The host runtime's thread model, cancellation rules and offload mechanism — the concurrency boundaries a change has to respect, stated as contracts. The code is the record of their implementation. See [architecture.md](architecture.md) for the layer overview, [coroutine.md](coroutine.md) for the coroutine lifecycle and API contracts, and [testing.md](testing.md) for the regression suites.

Axioms:

- the loop thread does loop work only — all I/O, timers and coroutine resumption happen there, plus bounded small computation;
- every coroutine belongs to a scope that joins its children;
- a deadline and a shutdown are the same thing: a cancelled scope;
- every resumption goes through the ready queue, so stack depth stays bounded.

**Threads.** Three roles: the loop thread; an offload pool, created lazily on first use and sized from the hardware, which is the single exit from the loop for blocking or CPU-bound work (plugin ABI cycles are its main user); and a log drain thread. A command that never offloads never spawns a worker.

**Descriptor callbacks.** Unregistering a descriptor revokes any pending dispatch callback before its context may be destroyed, in both readiness dispatch and sustained poll-failure shedding. Registrations remain independent even when they share a callback and context.

**Structured concurrency.** Tasks are lazy: awaiting one schedules the child through the ready queue and resumes the parent only after the child has fully retired — it is neither an inline call nor a cancellation checkpoint. Scopes come in two supervision flavors: fail-fast cancels the siblings on the first child defect, while supervisor keeps them running and reports defects for observation. Either way, no child failure is silently lost: unobserved defects are reported when the scope exits.

**Cancellation is scope state.** Deadline, timeout, cancel and shield combinators each run a body in a child scope; cancellable waits are checkpoints where a cancelled scope surfaces as a control-flow signal outside the ordinary exception hierarchy. Because a deadline is composed at the call site, lower layers take their time budget from the enclosing scope rather than from timeout arguments. Cancellation is sticky and walks the scope tree without allocating; broad catches must rethrow the control-flow signal first. At the plugin boundary it is translated to and from the C ABI status vocabulary, and only host-initiated cancellation is treated as control flow. Cancellation hooks run synchronously and must not block, destroy scopes, or re-enter the runtime.

**Leaving the loop.** Offloading runs a callable on the pool and delivers its result through the loop. Cancelling the await abandons the work packet — the await throws while the work finishes on its own — so a callable's captures must outlive the worker; the joined form instead delays the unwind until the worker actually finishes. Cooperative callables receive a stop request; a non-cooperative one cannot be interrupted, and an indefinitely blocked worker prevents shutdown from completing — there is no hard kill. Submitted work drains before the runtime returns.

**The plugin bridge.** One cycle runner owns the delivery state of every plugin call: cancellation, defect observation, result publication and subscriber release. Protocol sessions never mutate that delivery state. A synchronous session occupies one worker for its whole ABI cycle; an asynchronous session runs loop-driven steps whose HTTP waits occupy no worker. Every exchange carries a wall-clock budget. Cancelling a cycle cancels its worker wait and in-flight HTTP, while borrowed resources survive to real completion; only then is the result published.

The synchronous bridge returns its own result or defect to the worker instead of writing into the cycle. Async protocol and HTTP ownership are separate: the ABI session applies commands synchronously to a loop-thread HTTP pump bound to the session's nursery, and HTTP tasks publish immutable completion events back to the pump. Global cancellation is latched without allocation, cancels in-flight exchanges, and wakes the completion consumer, so an allocation failure cannot prevent cancellation. Finishing likewise latches the stopping phase without allocating, cancels in-flight exchanges, waits for all active HTTP tasks to record their completions, and lets the enclosing nursery reap every HTTP frame before returning.

**HTTP connection pooling.** `http::ConnectionPool` runs strictly on the loop thread with no internal locking or background tasks: HTTP/2 connections negotiated via ALPN (`h2`) when `libnghttp2` is loaded at startup multiplex concurrent exchanges over a single connection using a cooperative leader/follower pump over `net::StepStream` (cancelling one stream sends `RST_STREAM(CANCEL)` without disrupting sibling streams) and open a parallel connection once existing multiplexed connections reach the peer's concurrent-stream limit, while HTTP/1.x exchanges check out an idle connection exclusively and open a parallel connection when existing entries for the same key are busy (intentionally trading unbounded active same-origin concurrency for eliminating head-of-line blocking; there is currently no per-key active connection cap). Idle entries are capped by `max_idle_connections` (LRU eviction) and `idle_timeout` (client-side idle lifetime cap, combined with peer `Keep-Alive` timeouts by taking the earlier deadline, lazily swept using the loop clock on acquisition); `close()` removes all entries immediately, closes idle transports synchronously, and defers closing active ones until their last lease unwinds. Callers must ensure the pool outlives every exchange started against it; violating this terminates in production, with an assertion in Debug.

**Network multiplexing (QUIC).** A QUIC connection runs entirely on the loop thread without dedicated I/O threads or background tasks: non-blocking UDP readiness and QUIC event timers are driven cooperatively by a single leader/follower pump shared across concurrent stream opens, incoming-stream accepts, and stream reads/writes. Each stream permits at most one pending reader and one pending writer concurrently (with write-side finish serialized against writes), while local reset, stream close, and connection close/failure wake all parked operations immediately. Callers own stream lifetimes and must ensure each stream outlives every pending operation invoked on it (letting woken operations unwind before destroying the stream) and a connection outlives every stream created from it and every pending connection or stream operation — violating either lifetime contract terminates in production, with an assertion in Debug; peer-initiated streams are received only when the connection's incoming-stream policy enables them and an upper-layer task runs an accept loop.

## Blocking-operation inventory

Network waits never park the loop thread: sockets are non-blocking and TLS waits on readiness. The remaining blocking or synchronous points are sanctioned, and every new one needs the same scrutiny:

| Point | Where it lives | Bound |
|-------|----------------|-------|
| startup file and loader I/O | main thread, before the loop starts | once per process |
| trust material (CA bundle) | built off-loop into an immutable shared snapshot | rebuilt only explicitly; handshakes never touch the filesystem |
| network-interface metadata | offloaded live snapshot, no cache | the caller's deadline |
| entropy acquisition | synchronous, by documented exception | no wall-time bound; cryptographic failure is an operational error, never a silent fallback to weaker randomness |
| plugin ABI cycle | offloaded — a synchronous cycle holds one worker, an asynchronous step holds none | the per-exchange budget |
| log write | handed to the drain thread | a full queue discards the newest record |
| CPU-intensive work | any offload call site | structurally bounded by the configuration |
| poll-failure backoff | loop thread, inside the event source | at most 50 ms per impaired poll round, and only while the event source is already failing |

Anything not listed here must leave the loop through the offload primitive.

The poll-failure backoff is the one sanctioned point that cannot leave the loop: it paces the loop while the loop's own event source is impaired, so offloading it would move the pacing onto a worker that the failing source never wakes. The bound is the 50 ms cap in `src/coro/loop.cpp`; a signal that interrupts the sleep only shortens the round.
