# Changelog

All notable user-visible changes are recorded here, newest first; breaking changes come first within a version. Detailed migration guidance lives in [docs/custom-drivers.md](docs/custom-drivers.md) — entries link to it rather than repeat it. The plugin C ABI stability promise is defined in that same document. Release bodies on GitHub Releases are copied from the matching section here.

## [Unreleased]

### Added

- Runtime-loaded HTTP/2 (`libnghttp2` ABI 14, >= 1.41.0) support for HTTPS requests and DNS-over-HTTPS with single-connection stream multiplexing, automatic fallback to HTTP/1.1 when unavailable or not negotiated via ALPN, and status reporting in `yaddnsc info`.

## [1.3.0] - 2027-01-01

### Breaking

- `-d`/`--debug` and `--log-level` are now global options that must precede the subcommand (for example `yaddnsc -d run` or `yaddnsc --log-level=debug dns resolve <hostname>`). Invocations placing them after a subcommand, such as `yaddnsc run -d` or `yaddnsc run --log-level=...`, are now rejected; update existing scripts and service units accordingly.

### Added

- DNS-over-QUIC (`quic://`, RFC 9250) resolver support with single-connection stream multiplexing, automatically enabled when built against OpenSSL 3.2 or later with QUIC enabled; configuring a DoQ server on UDP port 53 is rejected.

### Changed

- Diagnostic logs now write to `stderr` instead of `stdout`, keeping CLI presentation output clean; one-shot diagnostic commands now default to `warn` logging (`-d`/`--log-level` still override), startup configuration and plugin-load rejections log at `error` instead of `critical`, and passing `--log-level=trace` to a build without `-DYADDNSC_ENABLE_TRACE=ON` emits a runtime warning.
- IPv6 interface address selection now inspects kernel address flags (Linux Netlink `RTM_GETADDR` and macOS/BSD `SIOCGIFAFLAG_IN6`), excluding tentative, DAD-failed, and deprecated addresses and preferring stable addresses over RFC 4941/8981 temporary privacy addresses.
- Subdomain update tasks now apply bounded random startup jitter to spread initial requests and exponential backoff (capped at one hour) across consecutive upstream failures when no provider `Retry-After` hint is present.
- HTTP transport now shares a connection pool across DNS-over-HTTPS, HTTP IP discovery, and provider drivers. Concurrent requests to the same origin no longer queue behind a single connection, and idle keep-alive connections are reused with LRU eviction and idle expiration.
- Default DNS connect and per-attempt timeouts were raised from 500 ms / 1500 ms to 2000 ms / 3000 ms for TLS and QUIC handshakes, and DNS-over-HTTPS queries now send message ID 0 with EDNS(0) padding.
- Memory allocation failures (`std::bad_alloc`) inside update tasks now fail fast and stop the run so an external supervisor can restart cleanly, while ordinary per-subdomain runtime defects remain isolated and retried.

### Fixed

- HTTP responses delimited by connection closure no longer treat transport failures as successful completion of a potentially truncated body, cap reads against the configured body limit, and treat EOF-delimited 205 responses as not self-delimiting.
- HTTP chunk-size metadata now observes the configured header-size limit regardless of how incoming data is split across reads.
- Asynchronous driver cleanup no longer depends on allocating a queued stop command to cancel in-flight HTTP requests.
- Asynchronous plugin defects during completion, resume, or cancellation are now preserved and propagated instead of being silently dropped or reported as successful updates.
- Fixed a potential use-after-free when a synchronous plugin exchange times out after bridge teardown, and fixed XML document move assignment so dependent query contexts are released before freeing the document.
- TLS streams no longer report an established connection after a terminal read or write failure or an orderly TLS shutdown.
- DNS response parsing now treats EDNS(0) UDP payload sizes below 512 (including 0) as 512 and relaxes name-compression indirection limits while retaining cycle detection, avoiding false rejections of valid responses.
- Fixed build failures under GCC 15 release builds, GCC 16 AArch64, and Clang builds with trace logging disabled.

## [1.2.0] - 2026-12-20

### Changed

- The plugin SDK now uses only its bundled private Glaze 7.8.2 under yaddnsc-owned paths. System and externally supplied Glaze installations are not supported, avoiding conflicts with distro-provided packages.

### Added

- RPM packaging for Fedora and openSUSE, with runtime and plugin development packages, configuration preservation, systemd scripts, and containerized installation checks.
- DEB container builds for Debian as well as Ubuntu.
- Alpine APK packages with optional OpenRC integration and upgrade checks.
- Pre-built Alpine-based `linux/amd64` and `linux/arm64` container images published to Docker Hub (`cyberkoo/yaddnsc`) under version tags, `latest`, and `nightly`.
- A continuously updated `nightly` pre-release with x86_64 and AArch64 packages.
- Stable GitHub releases now include DEB, RPM, and APK packages for x86_64 and AArch64, together with SHA-256 checksums.

### Fixed

- Development binaries built from detached checkouts without branch or tag refs now embed the commit hash instead of an empty version suffix.
- Plugin loading now contains exceptions thrown by `get_descriptor` and reports them as contract violations instead of letting them escape the loader.
- Driver library paths containing embedded NUL bytes are now rejected during loading.
- Asynchronous plugin destruction that finishes without a completion result is now treated as a fatal cleanup failure, preventing premature release of plugin resources.

## [1.1.0] - 2026-11-21

The host now implements plugin ABI 1.1; ABI 1.0 remains frozen and loadable. Migration guidance: [custom drivers](docs/custom-drivers.md).

### Breaking

- Bundled drivers now use the async execution group and require an ABI 1.1 host; an ABI 1.0 host rejects them at load. Their names and provider parameters are unchanged.

### Changed

- The async execution group is now recommended for new drivers. The synchronous group remains fully supported throughout ABI 1.x and runs as in ABI 1.0; only a future major version could retire it. See [custom drivers](docs/custom-drivers.md#entry-points).
- Bundled drivers report the provider's own error detail instead of a generic rejection message. Empty optional parameters use the same diagnostic as empty required ones.
- Bundled driver package versions move from 1.0.0/2.0.0 to 1.1.0/2.1.0.
- Cloudflare defaults TTL to `1` (automatic). Set `ttl` explicitly to retain a fixed TTL.
- Shared driver rejection logs use ERROR for non-transient HTTP failures and WARN for 429 and 5xx responses.

### Added

- Async plugin protocol and C++ SDK with event/PENDING updates, provider `Retry-After` propagation, async host services, loader mode selection, and full lifecycle support. Modules must export a complete async execution group and cannot mix sync and async execution symbols.
- Async HTTP exchanges return owned `AsyncHttpResponse` values through `AsyncExchangeResult`, including checked slot-capacity failures for single exchanges. The synchronous C++ exchange API is unchanged.
- Bounded async HTTP `when_all` and `when_any` groups with creation-time slot reservation, ordered results, completion policies, loser cancellation/drain, and observed update-cancellation outcomes in both result types. The plugin C ABI is unchanged.
- Optional ABI 1.1 host-services log-level query, with lazy SDK logging and fallback to the original log path.
- Shared SDK response helpers in `sdk/run_update.hpp` and parameter checks in `sdk/driver_common.hpp`. See [custom drivers](docs/custom-drivers.md).

### Security

- IP-source and driver request failures log the request path rather than the full URL, avoiding provider credentials in query strings.

### Fixed

- Synchronous plugin create failures snapshot instance-owned error text before mandatory destruction, preventing use-after-free during contract cleanup.
- Synchronous plugin create failures preserve `Retry-After` hints for retry scheduling instead of discarding them.
- Provider `Retry-After` hints longer than one hour are clamped to one hour before scheduling retries.
- Cloudflare rejects unsupported TTL values before issuing HTTP requests.
- Cross-origin 307/308 redirects carrying a request body are no longer followed; same-origin method and body replay is unchanged.
- TLS directory fallback honors `SSL_CERT_DIR` directory lists and fails closed for invalid explicit sources.
- `driver list`, `driver info`, and `dns resolve` validate only the configuration sections they use, so unrelated domain errors no longer block diagnostics.
- Redirects that leave a persistent origin recover when a connection is lost before an idempotent hop is answered. The redirect budget still spans every hop.
- TLS trust, certificate and negotiation failures are reported as handshake failures instead of unreachable hosts, so DoH/DoT diagnostics name the actual cause.
- Update intervals run from each cycle's scheduled start, preventing timer wake-up latency from accumulating into the long-run cadence.

## [1.0.0] - 2026-11-03

First stable release of the 1.0 line. The plugin C ABI is stable at version 1.0. There are no code changes since 1.0.0-rc.1.

## [1.0.0-rc.1] - 2026-10-27

### Fixed

- Parsing a URI during static initialization no longer risks an arithmetic fault: the scheme default-port table is constant-initialized, so the lookup is valid before any dynamic initializer runs regardless of link order.
- Unregistering an fd revokes its pending callback in both readiness and poll-failure dispatch, so removing another registration during a callback cannot dispatch a stale context afterwards.
- Loading a driver that requires a newer ABI minor reports the host as the outdated side even when the module exports no entry points the host knows: the version handshake runs before the entry-point symbol check, so an ABI 1.1 driver is no longer misreported as missing the v1 entry points.

## [1.0.0-alpha.7] - 2026-10-17

This revision keeps the plugin C ABI at **1.0** (frozen at 1.0.0-alpha.5; entry points and struct layouts are unchanged, so plugin binaries built against alpha.5 or later remain compatible) while revising the plugin SDK, build packaging and diagnostics. Migration steps: [SDK source API and migration notes](docs/custom-drivers.md#sdk-source-api-and-migration-notes).

### Breaking

- `Driver::validate()` is now pure virtual: every C++ driver must implement schema/semantic checks shared with update (parameterless drivers return success explicitly).
- `YADDNSC_DEFINE_DRIVER` takes a seventh argument — the minimum ABI minor the driver actually requires (`0` today). Descriptor strings must be literals or constexpr char arrays; pointers are rejected at compile time.
- Crypto helpers moved: include `<yaddnsc/sdk/signing.hpp>` (was `<signing.h>`) and link `yaddnsc::plugin_sdk_crypto` (was `yaddnsc::plugin_support_crypto`). Signing is header-only; no precompiled archive ships in `yaddnsc-dev`.
- The C++ SDK requires exactly Glaze v7.8.2 (bundled with `yaddnsc-dev`); other versions fail at configure time with a clear diagnostic.
- Host HTTP services accept exchanges only during an update, including through saved copies of the cycle's service table; calls from create/validate/destroy are rejected.

### Changed

- The SDK no longer imposes warning flags, `-Werror` or visibility settings on consumers; bundled drivers keep strict flags privately.
- Named-argument formatting and Simple URL templates scan the template once; inserted values are literal, `{{`/`}}` escape braces, unknown placeholders stay unchanged, duplicates resolve to the last value. (`{{a}}` with `a="VALUE"` used to render `{VALUE}` and now renders `{a}`.)
- `format_request` log output now includes a redacted `url=` field; JSON redaction parses real JSON and hides malformed content instead of emitting it raw. Consumers parsing request logs must adapt.
- Validation is stricter and shared between validate and update: required credential/identifier strings must be nonempty, TTL/`ttl_sec` cannot be negative, and both fail before any HTTP call. DNSPod's `global` and `record_line_id` are now truly optional with documented defaults.
- A null or undersized `out_error` no longer blocks an otherwise valid host service call.

### Added

- Pure-C plugins link `yaddnsc::plugin_abi` (no Glaze, no C++); XML and crypto are optional `find_package` components that degrade gracefully when their dependencies are missing.
- `yaddnsc-dev` installs minimal C/C++/crypto examples and an SDK version header, and no longer requires the exact-version host package — build-only machines can install just the SDK.

### Fixed

- DNSPod: an explicitly empty `record_line_id` is rejected instead of being sent upstream.
- JSON log redaction no longer leaks values containing separators (e.g. a token containing a comma).
- Logging argument evaluation can no longer throw into an update, and is skipped entirely when no logger is attached.
- Named-argument substitution no longer re-interprets inserted values as placeholders.
- The descriptor macro no longer miscomputes lengths for constexpr pointers.
- XML response buffers are released even when C++ string/vector allocation fails mid-conversion.
- The systemd unit in DEB packages now embeds the packaging prefix (`/usr`) regardless of the configure-time `CMAKE_INSTALL_PREFIX`.
- The compiled-in default driver directory in DEB packages now follows the packaging prefix (`/usr`) as well — a package configured without `-DCMAKE_INSTALL_PREFIX=/usr` no longer looks for drivers under `/usr/local`.

## [1.0.0-alpha.6] - 2026-10-11

### Fixed

- Builds against system spdlog older than 1.15 work again.
- Spawned-child handles remain memory-safe beyond their group's lifetime.
- Awaiting a coroutine outside `coro::run` is reported as a programming defect instead of failing obscurely.
- Failure log messages use a consistent single-colon reason style.

## [1.0.0-alpha.5] - 2026-10-11

This release freezes the plugin C ABI at **1.0**.

### Breaking

- Configuration: the legacy `"ip_source": "url"` spelling is rejected — spell it `"http"`.
- Configuration: the `"txt"` record type is rejected at parse time — use `a` or `aaaa`.

### Changed

- The runtime was rebuilt on a structured coroutine stack — coroutine TCP/TLS/UDP transports, HTTP client, DNS resolvers, and the plugin bridge — and the legacy synchronous stack was removed.
- Concurrent DNS racing rolls forward on each transient failure instead of giving up.
- Logs drain on a background thread.

### Added

- `--log-level` command-line option and a `YADDNSC_ENABLE_TRACE` build switch.
- Structured diagnostics for configuration parse failures (missing values, unexpected tokens).

### Fixed

- Redirect hops replay without leaking host-managed headers.
- IPv6 DNS server addresses are accepted in either spelling.

## [1.0.0-alpha.4] - 2026-10-01

### Breaking

- Configuration keys were standardized. Update existing configuration files before upgrading; the old keys are rejected as unknown fields, with no compatibility aliases or automatic migration:

  | Previous key | Migration |
  |---|---|
  | Top-level `driver` | Rename to `drivers`. Keep `domains[].driver` unchanged. |
  | `resolver.use_custom_server` | Rename to `resolver.use_custom_servers`. |
  | `domains[].subdomains[].driver_param` | Rename to `driver_params`; keep its contents unchanged. |
  | `resolver.address` or `resolver.ipaddress`, with `resolver.port` | Move the server into `resolver.servers`, for example `"servers": [{"address": "1.1.1.1", "port": 53}]`, and remove the direct fields. |
  | `domains[].subdomains[].ip_type` | Remove it. The record's `type` selects the address family: `a` uses IPv4 and `aaaa` uses IPv6. |

- The plugin ABI is now versioned as major.minor; plugins built against alpha.3 must be rebuilt.

### Changed

- Crypto helpers moved into the plugin-support component.
- Non-64-bit targets are rejected before compilation.

## [1.0.0-alpha.3] - 2026-09-27

### Breaking

- The plugin interface was replaced with a C ABI plus host services, and the SDK now ships as an installable package. Plugins written against the earlier C++ interface must be rewritten.

### Added

- Bootstrap DNS resolution replaces `getaddrinfo` for outbound endpoints, configured with the new top-level `bootstrap_dns` key.
- Shuffle resolver strategy and apex FQDN handling.
- A cancellable in-house HTTP stack replaces cpp-httplib, with reusable HTTP/1.0 connections and hardened HTTP/1.x handling.

### Changed

- Configuration validation reports every error at once, with clearer wording.

## [1.0.0-alpha.2] - 2026-08-05

### Removed

- The deprecated system libresolv backend; the native DNS resolver is the only backend.

### Security

- HTTPS server certificate verification is fail-closed by default, TLS peer identity is verified for IP literals, and implicit local CA trust was dropped.
- API credentials no longer leak into logs or configuration parse errors.
- Protocol hardening against DNS query/response spoofing, HTTP response-header smuggling, mDNS spoofing, malformed RDATA and oversized names, and malformed URI ports.

### Fixed

- Driver auto-discovery tolerates foreign or broken libraries in the driver directory, and drivers whose `create()` returns null are rejected.
- Non-positive update intervals and invalid `driver_dir` values are rejected as configuration errors.
- A use-after-scope in the deferred CLI callback of the `test` subcommand, and the system-spdlog build failure.

## [1.0.0-alpha.1] - 2026-07-24

First alpha of the 1.0 line. Highlights relative to the 0.x series:

### Added

- DNS driver plugin framework with eight providers, protocol tests, and signing utilities.
- Native DNS resolver promoted to the default; the system libresolv backend is deprecated.
- DNS-over-HTTPS and DNS-over-TLS support, and concurrent queries across multiple resolver servers.
- mDNS IP source for discovering LAN device addresses.
- Interactive CLI with inline diagnostic subcommands, and shell completions for bash, zsh, and fish.
- EDNS0 support.
