# Logging Standard

This document is the project-level owner for diagnostic logging in yaddnsc. It translates the general discipline in [Quality & Process](../rules/04-quality-and-process.md#logging) into concrete layer boundaries, stream routing, default severities, compile-time gating, and per-subsystem event placement. Entry points per layer are summarized in [Architecture](architecture.md#logging-entry-points).

## Output Streams and Default Levels

- **Diagnostic logs always go to `stderr`.** User-facing CLI presentation goes to `stdout` (or `stderr` for CLI usage/command errors). Separating the streams keeps machine-readable commands (`config show`, `driver list`, `dns resolve`) clean even when warnings are emitted.
- **Process-mode defaults:**
  - `yaddnsc run` defaults to `info`.
  - One-shot diagnostic commands (`config`, `driver`, `interface`, `dns`, `info`) default to `warn` so routine startup summaries do not clutter interactive use.
  - `config test -q` suppresses all diagnostic logging (`off`), overriding `-d` and `--log-level`.
- **Global CLI overrides:** `-d`/`--debug` selects `debug`; `--log-level` selects one of `error`, `warn`, `info`, `debug`, `trace` and takes precedence over `-d`.

## Compile-Time TRACE Gating

Infrastructure `SPDLOG_TRACE` records and the coroutine runtime's `Loop::TraceSink` are compiled out by default (`YADDNSC_ENABLE_TRACE=OFF`, which sets `SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_DEBUG`). Application `YLOG_TRACE` and plugin SDK `YADDNSC_*SDK_LOG_TRACE` records remain runtime-filtered through the logger's enabled-level check.

When `--log-level trace` is requested in a build where `SPDLOG_ACTIVE_LEVEL > SPDLOG_LEVEL_TRACE`, `logging::LevelScope` emits a single `WARN` explaining that infrastructure and loop `TRACE` logs were compiled out and that `-DYADDNSC_ENABLE_TRACE=ON` is required to enable them.

## Single-Owner Rule (Log Once at the Decision Boundary)

Every failure or state transition has **one** severity owner:

1. **Pure domain (`src/domain/`)** never logs.
2. **Fallible infrastructure returning `std::expected`** (`src/infrastructure/{network,http,dns,ip_source,config,plugin}`):
   - **Must not** log `ERROR` or `CRITICAL` for caller-handled operational failures (socket/TLS/QUIC handshake failure, HTTP failure, DNS lookup failure, IP source failure, config/plugin load failure). Return the diagnostic detail in the error value and log only at `DEBUG` or `TRACE` when lower-level detail (such as OpenSSL error queues or per-attempt telemetry) is lost in the returned error type.
   - **May** log `WARN` only when the layer itself degrades and continues without propagating failure (for example, `TCP_NODELAY` failure while keeping Nagle enabled, unsupported `SO_BINDTODEVICE` ignored once per process, skipping an invalid bootstrap DNS server, or mDNS falling back to `INADDR_ANY`).
   - **May** log `ERROR` only for non-propagating internal contract violations (such as a `noexcept` plugin `destroy` entry throwing or missing).
   - **May** log `CRITICAL` only immediately before aborting an unrecoverable state (such as `fatal_async_cleanup_failure`).
3. **Decision boundaries (`src/application/`, `src/composition/`)** own the business and process severity (`INFO`, `WARN`, `ERROR`, `CRITICAL`) once the outcome's consequence is known.
4. **Bundled drivers (`driver/`) and SDK update helpers (`include/yaddnsc/sdk/run_update.hpp`)**:
   - Log redacted outbound requests at `DEBUG` and truncated raw response bodies at `TRACE`.
   - Log provider-specific success details at `DEBUG` (never `INFO` — `application` owns the `INFO` update confirmation).
   - Log deprecated driver parameters at `WARN`.
   - Log upstream rejection details through the SDK helpers (`transient_rejection` at `WARN` for 429/5xx; `reject_with_error`, `reject_with_errors`, or `status_rejection` at `ERROR` for permanent 4xx or response parse failures). `application` repeats driver-reported `UPDATE_FAILED` errors only at `DEBUG` so one upstream failure is never double-logged as `ERROR`.

## Severity Definitions

| Level | Consequence for the process | Operator expectation |
|-------|-----------------------------|----------------------|
| `TRACE` | Single I/O call, packet/RR parse step, raw truncated payload, or event-loop tick | High volume; enabled only when tracing one interaction or protocol exchange |
| `DEBUG` | Lifecycle step of one cycle, request, connection, retry, failover, or resource discovery | Primary troubleshooting view (`-d`); tells the full story of a single run without packet-level noise |
| `INFO` | Process startup/shutdown milestones, explicit security overrides, and completed primary work (record updated) | Default daemon view; quiet during steady state when IPs do not change |
| `WARN` | Self-healing degradation or expected transient failure handled by retry, failover, fail-open, clamping, or fallback | No immediate operator action needed; worth investigating if persistent |
| `ERROR` | Current unit of work failed without self-recovery, operator intervention is needed (bad config, invalid credentials, permanent provider 4xx, unexpected cycle exception, plugin ABI violation), or startup rejected an invalid configuration | Requires attention or configuration/credential fix |
| `CRITICAL` | Process termination is imminent or process invariants are broken beyond safe recovery (unhandled top-level exception, all supervised update tasks died unexpectedly, unprovable async plugin cleanup abort) | Immediate crash/restart investigation |

## Per-Layer Event Matrix

| Subsystem | `TRACE` | `DEBUG` | `INFO` | `WARN` | `ERROR` | `CRITICAL` |
|-----------|---------|---------|--------|--------|---------|------------|
| `composition/daemon` & `composition/shared` | Loop trace sink (`coro`) | Active bootstrap DNS server discovery | Startup summaries (driver count, HTTP/2 runtime), startup stop signal | Degraded optional startup (no bootstrap DNS, no TLS/QUIC trust context, skipped plugin, zero loaded drivers) | Startup configuration, plugin load, environment, or resolver rejection | Unhandled top-level exception |
| `application` (`main_loop`, `subdomain_task`, `update_task`) | Fine-grained per-step tracing (`YLOG_TRACE`) | Initial jitter delay, task stopped, unchanged skip, change/force decision, driver failure echo | Stop signal received, update loops started, tasks drained, **record updated** | Unchecked driver validation, interval/Retry-After clamping, IP source failure/timeout, DNS read failure/timeout (fail-open), cycle timeout | Startup driver config rejection, missing driver (`NOT_FOUND`), unhandled driver exception (`UNKNOWN`), unexpected cycle exception, timer range exhausted | All subdomain tasks died unexpectedly |
| `infrastructure/dns` | Per-backend query start/success/cancel/negative answer, bootstrap negative answer (`NODATA`/`NXDOMAIN`), per-RR packet parsing, empty NODATA result | Individual resolver registration, lookup start, resolved records, per-backend failure, retry attempt, UDP-to-TCP truncation fallback, bootstrap resolved addresses & failures, `resolv.conf` parse skip, all-resolver exhaustion | Custom resolver summary (`Configured N custom resolver(s)`) | Invalid bootstrap server skipped | — | — |
| `infrastructure/http` | Wire request/response status & byte count, keep-alive expiration, fresh connection dial | Negotiated HTTP/1.x or HTTP/2 connection, completed HTTP exchange (version, status, byte count), redirect followed, `CONNECTION_LOST` replay on fresh connection, HTTP/2 runtime loading, HTTP/2 `GOAWAY`/stream reset/invalid frame | — | — | — | — |
| `infrastructure/network` (`transport`, `tls`, `quic`) | Socket read/write/connect wait & syscall errors, TLS read/write failures, QUIC fd wait & stream I/O errors, multicast option errors | Trust store discovery fallback details, TCP connect failure, TLS/QUIC session established (peer, IP, protocol/cipher, ALPN), TLS/QUIC context or session setup failures, TLS/QUIC handshake failures (with OpenSSL error queue), interface bind failure | Explicit `SSL_CERT_FILE` / `SSL_CERT_DIR` trust override | Invalid `SSL_CERT_FILE`, `TCP_NODELAY` fallback, unsupported `SO_BINDTODEVICE` ignored | — | — |
| `infrastructure/ip_source` | mDNS discarded packets (wrong port, unparseable, no matching records) | Interface candidate count, HTTP IP source request failure & resolved IP, mDNS start, auto-selected interface & resolved IP | — | mDNS interface missing or lacking IPv4 (fallback to `INADDR_ANY`) | — | — |
| `infrastructure/plugin` | Plugin descriptor metadata, optional symbol lookup miss | Driver loaded/unloaded, driver HTTP transport failure | — | Duplicate driver skipped, plugin-originated cancellation degraded to retryable failure | Plugin ABI contract violation (`create` handle leak, `destroy` missing or throwing) | Fatal unprovable async cleanup (`std::abort`) |
| `driver/` & SDK helpers | Truncated raw HTTP response body | Redacted HTTP update request, provider-specific update success detail | — | Deprecated driver parameter, HTTP transport failure, transient 429/5xx upstream rejection | Permanent 4xx upstream rejection, response parse failure, provider API error | — |
| `infrastructure/logging` | — | Effective log level set | — | Queue overflow drop count at shutdown, `--log-level trace` when `TRACE` is compiled out | — | — |

## Message Formatting and Lazy Evaluation

Follow [Message Text](../rules/04-quality-and-process.md#message-text) and [Lazy Argument Evaluation](../rules/04-quality-and-process.md#lazy-argument-evaluation) on every call site:

- Guard expensive or side-effecting `SPDLOG_*` arguments — especially `detail::ssl_errors()` (which drains OpenSSL's error queue), `peer_label()`, `http::redacted_url(...)`, `support::redacted_uri_credentials(...)`, `path.string()`, `fmt::join(...)`, and `std::strerror(errno)` — with `logging::level_enabled(...)`. When skipping `detail::ssl_errors()`, call `ERR_clear_error()` in the `else` branch so stale OpenSSL errors do not leak into subsequent calls.
- Application `YLOG_*` macros and SDK `YADDNSC_*SDK_LOG_*` macros evaluate their arguments lazily after checking `is_enabled` / `log_enabled`.
- Include the identifying target (`fqdn` and record type, driver `"name"`, resolver `#id`, or `host:port`) whenever a log line can interleave across concurrent subdomain tasks.
- Follow one consistent formatting style across every layer: double quotes (`"{}"`) for all quoted tokens/paths/names/URLs, bare values for numbers, IPs, `host:port`, enums, HTTP methods, and protocol/ALPN/cipher tokens, and flat natural prose without parenthesized qualifier suffixes or `key=value` pairs.
