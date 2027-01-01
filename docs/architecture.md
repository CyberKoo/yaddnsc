# Architecture Notes

This is a maintainer-oriented overview. It records the boundaries a change has to respect, at the level of layers and mechanisms; the code itself remains the record of how any one module is built. The document deliberately describes coupling, not implementation: symbol names, module inventories and other details that move with refactors are intentionally omitted — read the code for those. Companion documents: [runtime-flow.md](runtime-flow.md) for the business update cycle, [concurrency.md](concurrency.md) for the thread and I/O model, [coroutine.md](coroutine.md) for the coroutine runtime contracts, [plugin-abi.md](plugin-abi.md) for the driver ABI contract, and [custom-drivers.md](custom-drivers.md) for the driver guide.

## Layers

The dependency direction is

`domain` ← `application` ← `infrastructure` ← `composition/shared` ← `composition/{daemon, diagnostics}` ← executable

with the coroutine runtime and the domain as independent bases that depend on nothing above them. The direction is enforced by the CMake target graph and the `architecture_guard` ctest; the guard's concrete check list lives with its script and is not restated here.

- `src/domain/`: business rules and value types. Values in, values out; no infrastructure, no third-party libraries, no clock reading.
- `src/application/`: the use cases, and the ports through which they reach external capabilities. Each capability has a contract header under `ports/`; port headers carry contracts and value types, not formatting or call-site conveniences. Application code names domain types, the public coroutine API and the injected ports — concrete implementations, third-party libraries and the dynamic loader are reached only from the layers below.
- `src/coro/`: the coroutine runtime, a base module beside the domain. See [concurrency.md](concurrency.md) and [coroutine.md](coroutine.md).
- `src/infrastructure/`: the implementations of external capabilities — network, HTTP, DNS, IP sources, the plugin host, configuration, logging — each behind the port it serves. A lower module offers its capability upward through injection and never includes a concrete sibling; adapters bind ports to implementations. Within networking, the transport contracts stay free of TLS and QUIC library headers: generic multiplexed QUIC connection/stream abstractions and the non-blocking `StepStream` contract sit in the transport layer while their OpenSSL implementations live in the TLS/QUIC sub-layers. HTTP/2 support lives inside `yaddnsc_http` using runtime-loaded `libnghttp2` ABI 14 (via `support::SharedLibrary` and pinned header-only CPM `nghttp2` sources); `<nghttp2/...>` is restricted to the private runtime/session files and is never linked at build time.
- `src/cli/`: argument parsing and output presentation. It normalizes argv into semantic application requests (choosing between the daemon request and the diagnostic request union) and a separate process-wide logging override without entering composition or daemon modules. User-facing output is presentation, not logging. Presenters consume structured views and do not parse configuration or reach infrastructure; composition owns those translations.
- `src/composition/shared/`: dependency-assembly recipes and process resources shared by daemon and one-shot diagnostics, with no command-line or process-mode dependency.
- `src/composition/daemon/`: the long-running process composition root. It consumes the semantic daemon request and the process-wide logging override, and owns stop signals, the update loop and their lifetimes without depending on the CLI or the one-shot diagnostic execution path.
- `src/composition/diagnostics/`: one-shot diagnostic composition root. The runner exposes one entry point over the semantic diagnostic request union and owns logging, presentation error boundaries and internal dispatch to grouped handlers.
- `src/main.cpp`: the executable entry and process-mode selector. It routes the parsed top-level mode to either the daemon entry or the one-shot diagnostic runner.
- `src/support/` and `include/yaddnsc/`: host-internal support utilities (including the pure RFC 3986 URI codec and lightweight platform wrappers) and the public plugin SDK surface. `include/yaddnsc/util/` holds the single shared implementation of string/format/URL utilities used by both the host and the SDK; plugins must consume them only through `<yaddnsc/sdk/...>` re-exports, never by including `<yaddnsc/util/...>` directly.
- `driver/`: bundled provider plugins, built against the public SDK only.

### Logging entry points

Each layer has exactly one designated diagnostic entry point. The general discipline is in [Quality & Process](../rules/04-quality-and-process.md#logging), and the stream routing, default levels, single-owner rule, and per-layer event matrix live in [Logging Standard](logging.md).

| Layer | Entry point |
|-------|-------------|
| Domain | none — diagnostics belong to the caller; the layer holds no logging dependency |
| Coroutine runtime | an injected trace sink, wired to the central backend by composition; the module itself holds no logging dependency |
| Application | an injected log port, plus its formatting facade |
| Infrastructure / support | the centrally configured backend; no independent sinks |
| SDK / plugins | the Host Services log callback; C++ helpers use the SDK log macros |
| CLI / composition / daemon | the same backend for host diagnostics; user-facing output is presentation |

The Host Services adapter translates C ABI log records into the internal contract, so changing the internal logging contract touches the host adapters, never the C ABI.

Diagnostic logs are written to `stderr`, keeping `stdout` free for CLI presentation. The executable passes the root-level `--log-level` or `--debug` override separately to the selected daemon or diagnostic runner: `run` defaults to `info`, one-shot diagnostic commands default to `warn`, and quiet configuration validation (`config test -q`) suppresses diagnostic logging regardless of the requested global level.

## Manual boundary review

The architecture guard enforces the boundaries above textually — includes, layering, thread facilities, and the rule that `rules/` stays fact-free. What it cannot judge is reviewed by hand, on every change that touches the corresponding area:

- **No blocking work on the loop thread**, including lazy loaders hidden in system or third-party libraries (trust stores, entropy sources). Blocking or CPU-bound work leaves the loop through the offload primitive — see the [blocking-operation inventory](concurrency.md#blocking-operation-inventory).
- **Clock domains do not cross as absolute timestamps.** Only remaining durations are translated between a worker clock and the loop clock.
- **Simplifications preserve cancellation.** Empty buffers, invalid streams and other fast paths must still observe an already-cancelled scope.
- **Textual checks have limits.** Macros, generated code, templates, forward declarations and other non-ordinary constructs can evade the guard; review those forms by hand rather than trusting the check.

## Plugin boundary (v1)

Drivers are runtime-loaded shared libraries talking to the host exclusively through the **v1 C ABI** plus an optional C++ helper layer. What crosses the `.so` boundary is C-representable: fixed-width integers, length-delimited borrowed buffers, and plain structs with explicit sizes. The ABI contract — versioning, verification, struct layout, validation, capability, cancellation and lifetime rules — lives in [plugin-abi.md](plugin-abi.md); the driver-authoring guide is [custom-drivers.md](custom-drivers.md).

Host-side wiring:

- The loader validates one execution group and produces an immutable driver package. The package owns the loaded image, its descriptor and the canonical record capabilities; raw ABI bits and loading state do not escape it. The catalog is only a package registry, while package creation and registration are coordinated by composition.
- The gateway checks capabilities and asks the package for a protocol session; it does not branch on the execution mode. Synchronous sessions occupy an offload worker for the ABI cycle. Asynchronous sessions are driven as loop-side steps whose HTTP waits occupy no worker.
- One cycle runner owns cancellation, result publication, defect observation and subscriber release for every protocol. Each session drains its real worker/HTTP resources before publication. Async HTTP has its own actor: protocol steps submit commands and consume immutable completion events instead of sharing mutable operation state with HTTP tasks.
- Host Services contexts track a cycle's phase and are destroyed with it; HTTP is accepted only during an update. The host owns the HTTP client and log sink, and calls every plugin entry through an exception firewall.
- Each update runs on a fresh driver instance. Package leases keep the loaded image alive until every instance and callback has retired; instances of one package may update concurrently, each serving one update at a time.

See [plugin-abi.md](plugin-abi.md) before changing the interface, and [custom-drivers.md](custom-drivers.md) before building a module outside the project build.
