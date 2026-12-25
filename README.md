# yaddnsc — Yet Another Dynamic DNS Client

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![CI](https://github.com/CyberKoo/yaddnsc/actions/workflows/ci.yml/badge.svg)](https://github.com/CyberKoo/yaddnsc)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/23)
[![codecov](https://codecov.io/github/CyberKoo/yaddnsc/graph/badge.svg?token=OA6OJQ3MN6)](https://codecov.io/github/CyberKoo/yaddnsc)
![Linux](https://img.shields.io/badge/Linux-glibc%20%7C%20musl-FCC624?logo=linux&logoColor=black)
![macOS](https://img.shields.io/badge/macOS-arm64-000000?logo=apple)

> **Status:** stable — see [GitHub Releases](https://github.com/CyberKoo/yaddnsc/releases) for the latest version. `master` tracks releases, `dev` accumulates changes intended for the next one, and `v0.x` remains available for older toolchains. The driver plugin ABI is v1, currently at **version 1.1**; its 1.0 layouts are **stable since the 1.0.0 release**: a plugin built against ABI 1.0 loads and runs on every host implementing ABI 1.x. Those 1.0 types were frozen at 1.0.0-alpha.5; plugins built against alpha.1–alpha.4 predate that freeze and must be recompiled. Minor 1 added the async execution group and an optional log-level query — both additive, neither moves an existing offset. **Write new drivers against the async group**; the synchronous group remains fully supported across ABI 1.x and is not the recommended path for new work (see [custom drivers](docs/custom-drivers.md#entry-points)). A plugin loads when its major matches and its minor is no higher than the host's. A different major means the plugin was built for a different ABI generation; a newer minor means the host is older than the plugin requires (upgrade yaddnsc).

yaddnsc is a dynamic DNS client. For every configured record it periodically acquires an IP address — from a local network interface, an HTTP(S) endpoint, or multicast DNS — and compares it with the address currently published in DNS. When the two differ, it submits an update through a provider-specific driver. A single JSON file manages any number of domains, and each record can carry its own type, address source, and update interval.

## Contents

- [Features](#features)
- [Installation](#installation)
- [Quick Start](#quick-start)
- [Command-Line Usage](#command-line-usage)
- [Configuration](#configuration)
- [IP Address Sources](#ip-address-sources)
- [DNS Resolver](#dns-resolver)
- [TLS and CA Certificates](#tls-and-ca-certificates)
- [Running as a Service](#running-as-a-service)
- [Troubleshooting](#troubleshooting)
- [Further Documentation](#further-documentation)
- [License](#license)

## Features

- Multiple domains and records managed from one JSON configuration.
- Independent record type (A/AAAA), address source, and update interval per record, plus an optional forced-update interval per domain.
- Address acquisition from a local interface, an HTTP(S) endpoint, or mDNS.
- Twelve driver modules shipped as loadable plugins; additional drivers can be built against the installed SDK.
- DNS resolution over UDP/TCP, DNS-over-HTTPS, or DNS-over-TLS, with concurrent, fallback, and shuffle query strategies.
- Configuration validation before the update loop starts, and driver parameter validation in `config test`.
- Graceful shutdown on SIGINT/SIGTERM with cancellation of in-flight requests.
- Linux (glibc and musl) and macOS (arm64).

Driver parameters and credential requirements are documented in [DRIVERS.md](DRIVERS.md) (Chinese version: [DRIVERS_CN.md](DRIVERS_CN.md)).

## Installation

Pre-built packages are available on [GitHub Releases](https://github.com/CyberKoo/yaddnsc/releases), including the continuously updated [Nightly pre-release](https://github.com/CyberKoo/yaddnsc/releases/tag/nightly). You can also build from source, produce Debian, RPM, or Alpine packages, or build a container image.

### Build from Source

Requirements:

- CMake 3.28 or later
- OpenSSL 3.0 or later
- A C++23 compiler: GCC 14+, Clang 19+, or Apple Clang 15+
- A 64-bit target (pointer width 8 bytes)
- libxml2 (optional; without it the `namecheap` and `route53` drivers are not built)

All remaining dependencies are retrieved by the build system.

Debian/Ubuntu (Ubuntu 24.04 shown):

```bash
sudo apt install build-essential gcc-14 g++-14 cmake pkg-config libssl-dev
```

macOS:

```bash
brew install cmake pkg-config openssl@3
```

Configure, build, and install. On Ubuntu 24.04, prefix the configure command with `CC=gcc-14 CXX=g++-14` to select the supported compiler explicitly:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
sudo cmake --install build
```

When `CMAKE_BUILD_TYPE` is not specified the build defaults to Debug; pass `Release` for production use. The install tree places the executable in the `bin` directory of the prefix, driver modules in its library directory (`<prefix>/lib/yaddnsc/drivers` on a default install), and a sample configuration under `<sysconfdir>/yaddnsc/config.json`. Use `-DCMAKE_INSTALL_PREFIX=...` to select a different prefix.

### Debian Package

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DYADDNSC_ENABLE_DEB=ON
cmake --build build --parallel
cpack --config build/CPackConfig.cmake -G DEB
```

Setting the prefix to `/usr` lets GNUInstallDirs select the distribution's multiarch library directory (`lib/x86_64-linux-gnu` on Debian/Ubuntu) for the packaged files; either way, the compiled-in default driver directory matches the packaged location.

Alternatively, `docker/build-deb.sh` builds the package inside a Debian or Ubuntu container (Ubuntu 24.04 by default) and writes the result to `deb-out/`; consult the script header for supported options.

### RPM Package

Fedora and openSUSE RPM builds provide `yaddnsc` for the client and bundled drivers, and `yaddnsc-devel` for plugin development. The runtime package preserves a modified `config.json` on upgrade and includes systemd integration. See [RPM package build](docs/development.md#rpm-package-build) for build instructions.

### Alpine Package

Alpine builds provide `yaddnsc` for the client and drivers, `yaddnsc-dev` for plugin development, and an optional `yaddnsc-openrc` service package. Modified configuration is preserved on upgrade. See [APK package build](docs/development.md#apk-package-build) for build instructions.

### Container Image

Pre-built Alpine-based images for `linux/amd64` and `linux/arm64` are available on [Docker Hub](https://hub.docker.com/r/cyberkoo/yaddnsc). The `latest` tag tracks the newest stable release, version tags match GitHub Release tags, and `nightly` tracks the newest nightly build:

```bash
docker pull cyberkoo/yaddnsc:latest
docker run -d --name yaddnsc \
  -v /etc/yaddnsc/config.json:/etc/yaddnsc/config.json:ro \
  cyberkoo/yaddnsc:latest
```

For a development build, use `docker pull cyberkoo/yaddnsc:nightly`. To build a local image instead, run `docker build -t yaddnsc .` with the Dockerfile in the repository root.

The image entrypoint is the `yaddnsc` executable; the default command is `run -c /etc/yaddnsc/config.json`.

## Quick Start

Create a `config.json`, validate it, and start the client:

```bash
yaddnsc config test
yaddnsc run
```

A minimal configuration using the Cloudflare driver:

```json
{
  "drivers": { "auto_discover": true },
  "domains": [
    {
      "name": "example.com",
      "update_interval": 300,
      "driver": "cloudflare",
      "subdomains": [
        {
          "name": "home",
          "type": "a",
          "ip_source": "http",
          "ip_source_param": "https://api.ipify.org",
          "driver_params": {
            "zone_id": "your-zone-id",
            "record_id": "your-record-id",
            "token": "your-api-token"
          }
        }
      ]
    }
  ]
}
```

Except for Route 53, every bundled driver updates an existing record; create the record with the provider first, then copy the identifiers it assigns (`zone_id`, `record_id`, and similar) into `driver_params`. The parameters of each driver are listed in [DRIVERS.md](DRIVERS.md).

## Command-Line Usage

```bash
# Start the update loop (./config.json is the default configuration)
yaddnsc run

# Specify a configuration file and enable debug logging
yaddnsc -d run -c /etc/yaddnsc/config.json

# Set the process-wide log level explicitly (overrides -d); trace requires a build with
# -DYADDNSC_ENABLE_TRACE=ON
yaddnsc --log-level=trace run

# Validate a configuration; -q suppresses the success message
yaddnsc config test -q

# Inspect configuration, drivers, interfaces, and resolver settings
yaddnsc config show
yaddnsc driver list
yaddnsc driver info <name>
yaddnsc interface list
yaddnsc interface ip <name>
yaddnsc dns resolver

# Perform a one-off DNS lookup
yaddnsc dns resolve <hostname> --type A

# Process-wide logging also applies to diagnostic commands
yaddnsc --log-level=debug dns resolve <hostname> --type A

# Print build information or version
yaddnsc info
yaddnsc --version
```

The `-c/--config` option is defined on the individual commands (`run`, `config test`, `config show`, `driver list`, `driver info`, `dns resolve`, `dns resolver`) and therefore follows the command name. The `interface` commands and `info` do not read a configuration file.

`-d/--debug` and `--log-level` are global options and must precede the subcommand. `--log-level` takes precedence over `-d` when both are present. Diagnostic logs are written to `stderr` so `stdout` stays clean for CLI output. `run` defaults to `info`, diagnostic commands default to `warn`, and `config test -q` still suppresses logging even when either option is passed. Passing `--log-level=trace` to a build without `-DYADDNSC_ENABLE_TRACE=ON` emits a warning that infrastructure and loop trace logs were compiled out.

Commands exit with a non-zero status on failure. One exception applies: `dns resolve` reports a failed lookup in its output but still exits with status 0; only usage errors produce a non-zero exit status.

Completion files for bash, zsh, and fish are installed by the package and by `cmake --install`. If completion is unavailable afterwards, start a new shell session.

## Configuration

yaddnsc reads `./config.json` unless `-c` selects another file:

```bash
yaddnsc run -c /etc/yaddnsc/config.json
yaddnsc config test -c /etc/yaddnsc/config.json -q
```

Because `-c` belongs to the leaf commands, `yaddnsc config -c ... test` is rejected; `config` is only a command group.

### Structure

```json
{
  "drivers": {
    "driver_dir": "/opt/yaddnsc/drivers",
    "load": ["cloudflare.so"]
  },
  "resolver": {
    "use_custom_servers": true,
    "strategy": "concurrent",
    "servers": [
      { "address": "1.1.1.1", "port": 53 },
      { "address": "https://1.1.1.1/dns-query" }
    ]
  },
  "domains": [
    {
      "name": "example.com",
      "update_interval": 300,
      "force_update": 86400,
      "driver": "cloudflare",
      "subdomains": [
        {
          "name": "home",
          "type": "a",
          "ip_source": "interface",
          "interface": "eth0",
          "driver_params": {
            "zone_id": "your-zone-id",
            "record_id": "your-record-id",
            "token": "your-api-token"
          }
        }
      ]
    }
  ]
}
```

The configuration format changed incompatibly during the 1.0.0 alpha series; see [CHANGELOG.md](CHANGELOG.md) for the migration tables. Validate a migrated file with `yaddnsc config test -c /etc/yaddnsc/config.json` before starting the client.

### Field Reference

| Object | Field | Description |
|---|---|---|
| `drivers` | `driver_dir` | Directory searched for driver modules. Defaults to the installed driver directory. |
| `drivers` | `auto_discover` | Load every module found in `driver_dir`. When enabled, the `load` list is ignored. |
| `drivers` | `load` | Explicit list of modules to load, for example `["cloudflare.so"]`. A module that cannot be loaded is a fatal error. |
| `resolver` | `use_custom_servers` | Use the servers below instead of the built-in default. See [DNS Resolver](#dns-resolver). |
| `resolver` | `servers` | List of DNS servers; required when `use_custom_servers` is `true`. |
| `resolver` | `strategy` | `concurrent` (default), `fallback`, or `shuffle`. |
| (top level) | `bootstrap_dns` | IP literal of the bootstrap DNS server used to resolve hostnames of outbound endpoints (DoH/DoT servers, `http` IP source URLs, provider API hosts). Default: `/etc/resolv.conf` nameservers. See [DNS Resolver](#dns-resolver). |
| `domains[]` | `name` | Managed domain, for example `example.com`. |
| `domains[]` | `update_interval` | Update interval in seconds. The default lower bound is 60, adjustable at build time. |
| `domains[]` | `force_update` | Interval in seconds at which an update is pushed unconditionally, without comparing against DNS. The interval restarts after a successful forced update; a failed attempt remains due for retry. `0` (default) disables it; otherwise the value must not be smaller than `update_interval`. |
| `domains[]` | `driver` | Name of the driver module handling this domain. |
| `domains[]` | `subdomains` | Records managed under this domain; at least one is required. |
| `subdomains[]` | `name` | Record label; `@` denotes the apex of the domain. |
| `subdomains[]` | `type` | `a` or `aaaa`; when omitted, `a` is assumed. Any other value is rejected when the configuration is parsed. |
| `subdomains[]` | `ip_source` | `interface`, `http`, or `mdns`. See [IP Address Sources](#ip-address-sources). |
| `subdomains[]` | `ip_source_param` | URL for the `http` source, host name for the `mdns` source; unused by `interface`. |
| `subdomains[]` | `interface` | Interface name. Required by the `interface` source; optional for the network-based sources. |
| `subdomains[]` | `update_interval` | Per-record interval in seconds. `0` (default) inherits the domain interval. |
| `subdomains[]` | `allow_ula` | Accept IPv6 unique-local addresses (fc00::/7) from any address source. Default `false`. |
| `subdomains[]` | `allow_local_link` | Accept IPv6 link-local addresses (fe80::/10) from any address source. Default `false`. |
| `subdomains[]` | `driver_params` | Driver-specific parameters. Valid only at subdomain level; see [DRIVERS.md](DRIVERS.md). |

### Update Comparison

Unless forced, an update is skipped only when DNS finds records of the configured type and all addresses match the local address. Failed lookups or missing records still trigger an update. If DNS returns different addresses, an update may be attempted every cycle even when the configured record is already correct.

### Credentials

`driver_params` commonly contains API tokens or keys. Keep the configuration file out of version control, restrict its permissions, and grant each token only the permissions the update requires:

```bash
chmod 600 /etc/yaddnsc/config.json
```

As a safeguard against accidental disclosure, `config show` masks values in `driver_params` whose key contains `token`, `password`, `secret`, or `key` (case-insensitive), printing them as `"***"`, and redacts credentials embedded in URLs — `scheme://user:pass@host` prints as `scheme://***@host` — in resolver server addresses and `ip_source_param`. The file on disk continues to hold the real values.

## IP Address Sources

### `interface`

Reads an address from a local network interface named by the `interface` field, which is mandatory for this source. A records receive an IPv4 address and AAAA records an IPv6 address. Unique-local and link-local IPv6 addresses are excluded unless `allow_ula` or `allow_local_link` is set.

### `http`

Issues a request to the URL in `ip_source_param` and parses the response body as a bare IP address. HTTPS endpoints are recommended. The URL is parsed strictly: whitespace and control characters are rejected at validation time. The optional `interface` field binds the outgoing request to a specific interface, subject to system routing and permissions.

### `mdns`

Resolves a multicast DNS name given in `ip_source_param`, which must end in `.local`. Only `a` and `aaaa` records are supported. This source is intended for devices on the local network; it depends on multicast traffic and is therefore generally unavailable in containers, across VPN tunnels, and on cloud networks. The optional `interface` field selects the interface used for the query and may be required for IPv6.

## DNS Resolver

Without custom configuration, the resolver queries a single built-in server, `1.1.1.1:53` unless changed at build time with `-DYADDNSC_DEFAULT_DNS_SERVER=...` and `-DYADDNSC_DEFAULT_DNS_PORT=...`.

Setting `use_custom_servers` to `true` replaces the built-in server with the configured list. At least one server must then be provided through `servers`; an empty custom resolver fails validation in `run`, `config test`, and `dns resolve`. When `use_custom_servers` is `false`, the configured server list is ignored.

The `address` of a server entry selects the protocol:

| Form | Protocol | Port |
|---|---|---|
| Bare IPv4 or IPv6 literal | DNS over UDP, with TCP fallback | Entry `port` (default 53) |
| `https://host/path` | DNS-over-HTTPS | Taken from the URI, default 443 |
| `tls://host[:port]` | DNS-over-TLS | Taken from the URI, default 853 |
| `quic://host[:port]` | DNS-over-QUIC (RFC 9250; auto-enabled when built with OpenSSL ≥ 3.2 QUIC support) | Taken from the URI, default 853 |

For the URI forms the `port` field of the entry is ignored; an explicit `:0` port is rejected. An IPv6 literal may be written bare (`2606:4700:4700::1111`) or bracketed (`[2606:4700:4700::1111]`). The bare form accepts IP literals only — a host name, an embedded port, a path, or a query is rejected by validation, because the classic resolver dials only the literal and the entry's nonzero `port`. DoT and DoQ addresses must not include a path, query or fragment. Whitespace and control characters in server addresses are rejected during validation.

With several servers configured, `strategy` controls the query order:

| Strategy | Behaviour |
|---|---|
| `concurrent` | Races up to three resolvers at a time, launching the next as each one fails, and adopts the first successful answer. |
| `fallback` | Queries resolvers sequentially in the configured order. |
| `shuffle` | Queries resolvers sequentially in an order randomized per query. |

If one server fails or finds no records, the other configured servers are still tried; the first usable answer is adopted.

### Hostname resolution (bootstrap DNS)

yaddnsc never calls `getaddrinfo`: the system resolver, `/etc/hosts` and NSS are not consulted. IP literals connect directly; every hostname outbound endpoint (a DoH/DoT server given as a host name, the URL of an `http` IP source, or a provider API host used by a driver) is resolved through the built-in classic DNS resolver using the bootstrap servers — the configured `bootstrap_dns` first, otherwise the `nameserver` entries of `/etc/resolv.conf`. If neither source yields a server, hostname endpoints fail fast with an actionable error at connect time; IP-literal endpoints are unaffected. A host name listed in `/etc/hosts` therefore does not resolve —configure the corresponding IP literal instead.

## TLS and CA Certificates

Server certificate verification is always enabled. The CA bundle is located by consulting, in order: the `SSL_CERT_FILE` environment variable, the OpenSSL default location, and a set of platform-specific system paths. If no bundle file is found, yaddnsc loads the colon-separated directories in `SSL_CERT_DIR` when it is set, or the OpenSSL default certificate directory otherwise. An invalid explicitly selected directory fails closed instead of falling back to another trust source; if no usable directory can be loaded, TLS connections fail. Verification is never disabled. To trust additional certificates, combine them into a single PEM bundle and point `SSL_CERT_FILE` at it:

```bash
export SSL_CERT_FILE=/etc/ssl/private/company-ca-bundle.pem
yaddnsc run
```

## Running as a Service

A systemd unit is installed when the systemd development files are detected at configure time; the Debian and RPM packages always include it. The unit validates the configuration before starting, restarts on failure, logs to the journal, and runs with a dynamically allocated user under restricted privileges.

```bash
yaddnsc config test -c /etc/yaddnsc/config.json
sudo systemctl daemon-reload
sudo systemctl enable --now yaddnsc
sudo systemctl status yaddnsc
journalctl -u yaddnsc
```

The unit reads `/etc/yaddnsc/config.json`. To use a different path, set `YADDNSC_CONFIG` in the optional environment file `/etc/yaddnsc/default/yaddnsc`. Because the service runs under a dynamic user, the configuration file must be readable by the service while remaining inaccessible to unrelated accounts.

### OpenRC on Alpine

The optional `yaddnsc-openrc` package installs an OpenRC service. Its `/etc/conf.d/yaddnsc` file selects the configuration path.

```bash
sudo rc-update add yaddnsc default
sudo rc-service yaddnsc start
sudo rc-service yaddnsc status
```

## Troubleshooting

| Symptom | Suggested checks |
|---|---|
| Driver not found | Run `yaddnsc driver list`; verify `driver_dir` and that the module was installed. |
| Configuration rejected | Run `yaddnsc config test` for the specific validation error. |
| DNS lookups fail | Run `yaddnsc dns resolver`; verify server address, port, and firewall rules. |
| HTTP source fails | Confirm the endpoint returns a bare IP address and is reachable over HTTPS. |
| TLS verification fails | Check system time, the CA bundle, and `SSL_CERT_FILE`. |
| mDNS yields no answer | Verify the `.local` name, multicast availability, and the selected interface. |
| Service fails to start | Inspect `systemctl status yaddnsc` and `journalctl -u yaddnsc`. |
| Driver rejected after upgrade | ABI major mismatch: rebuild against an SDK for the intended major. Plugin minor newer than host: upgrade yaddnsc, or use an SDK compatible with that host. |

## Further Documentation

- [DNS provider drivers](DRIVERS.md)
- [Custom drivers and ABI compatibility](docs/custom-drivers.md)
- [Plugin ABI contract](docs/plugin-abi.md)
- [Development and build](docs/development.md)
- [Testing and coverage](docs/testing.md)
- [CI and static analysis](docs/ci.md)
- [Architecture notes](docs/architecture.md)
- [Concurrency and I/O model](docs/concurrency.md)
- [Documentation map](docs/README.md)

## License

This project is distributed under the MIT License; see [LICENSE](LICENSE).
