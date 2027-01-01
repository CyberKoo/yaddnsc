# yaddnsc — Yet Another Dynamic DNS Client

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![CI](https://github.com/CyberKoo/yaddnsc/actions/workflows/ci.yml/badge.svg)](https://github.com/CyberKoo/yaddnsc)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/23)
[![codecov](https://codecov.io/github/CyberKoo/yaddnsc/graph/badge.svg?token=OA6OJQ3MN6)](https://codecov.io/github/CyberKoo/yaddnsc)
![Linux](https://img.shields.io/badge/Linux-glibc%20%7C%20musl-FCC624?logo=linux&logoColor=black)
![macOS](https://img.shields.io/badge/macOS-arm64-000000?logo=apple)

> **Status:** Stable. See [GitHub Releases](https://github.com/CyberKoo/yaddnsc/releases) for the latest version. `master` tracks releases, `dev` accumulates changes for the next release, and `v0.x` remains available for older toolchains. The driver plugin C ABI is stable at **v1.1** (ABI 1.0 plugins load unchanged on any ABI 1.x host). Write new drivers against the async execution group; see [Plugin ABI](docs/plugin-abi.md) and [Custom Drivers](docs/custom-drivers.md#entry-points) for compatibility rules and entry points.

yaddnsc is a dynamic DNS client. It periodically checks each record's IP address from a local network interface, an HTTP(S) endpoint, or mDNS, and compares it with what is currently published in DNS. When the address changes, it updates the record through a provider driver. One JSON file can manage multiple domains, with each record setting its own type, address source, and update interval.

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

- Manage multiple domains and A/AAAA records, each with its own IP source and update interval.
- Optional periodic forced updates per domain, with automatic backoff on errors or rate limits.
- Detect IPs from a local network interface, an HTTP(S) endpoint, or LAN mDNS.
- Query DNS over UDP/TCP, DoH, DoT, or DoQ, with concurrent or fallback lookups across multiple servers.
- Includes 12 DNS provider drivers and supports third-party plugins.
- Built-in subcommands for config validation, interface inspection, and DNS lookups.
- Linux packages, Docker images, systemd/OpenRC units, and macOS support.

See [DRIVERS.md](DRIVERS.md) ([中文](DRIVERS_CN.md)) for the list of providers and their parameters.

## Installation

Pre-built packages are available on [GitHub Releases](https://github.com/CyberKoo/yaddnsc/releases), including the [Nightly pre-release](https://github.com/CyberKoo/yaddnsc/releases/tag/nightly). You can also build from source, build DEB, RPM, or APK packages, or run the container image.

### Build from Source

Requirements:

- CMake 3.28 or later
- OpenSSL 3.0 or later (3.2+ with QUIC enabled for DNS-over-QUIC)
- A C++23 compiler: GCC 14+, Clang 19+, or Apple Clang 15+
- A 64-bit target (8-byte pointers)
- libxml2 (optional; required for the `namecheap` and `route53` drivers)

CMake fetches the remaining dependencies automatically.

Debian/Ubuntu (Ubuntu 24.04 example):

```bash
sudo apt install build-essential gcc-14 g++-14 cmake git pkg-config libssl-dev
```

macOS:

```bash
brew install cmake pkg-config openssl@3
```

Configure, build, and install. On Ubuntu 24.04, prefix the configure command with `CC=gcc-14 CXX=g++-14` so CMake picks GCC 14:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
sudo cmake --install build
```

Without `CMAKE_BUILD_TYPE`, CMake defaults to `Debug`; pass `Release` for production builds. Installation puts the binary at `<prefix>/bin/yaddnsc`, drivers in `<prefix>/lib/yaddnsc/drivers`, and a sample config at `<sysconfdir>/yaddnsc/config.json`. Pass `-DCMAKE_INSTALL_PREFIX=...` to change the prefix.

### Debian Package

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DYADDNSC_ENABLE_DEB=ON
cmake --build build --parallel
cpack --config build/CPackConfig.cmake -G DEB
```

With `-DCMAKE_INSTALL_PREFIX=/usr`, GNUInstallDirs picks the distro multiarch library directory (for example `lib/x86_64-linux-gnu` on Debian/Ubuntu). In either case, the default driver directory compiled into the binary matches the installed path.

You can also use `docker/build-deb.sh` to build inside a Debian or Ubuntu container (Ubuntu 24.04 by default). Packages are written to `deb-out/`; see the script header for options.

### RPM Package

On Fedora and openSUSE, RPM builds produce `yaddnsc` (client and built-in drivers) and `yaddnsc-devel` (plugin SDK). Upgrades keep any edited `config.json`, and the runtime package includes the systemd unit. See [RPM package build](docs/development.md#rpm-package-build) for details.

### Alpine Package

Alpine builds produce `yaddnsc` (client and drivers), `yaddnsc-dev` (plugin SDK), and an optional `yaddnsc-openrc` service package. Upgrades keep edited configs. See [APK package build](docs/development.md#apk-package-build) for details.

### Container Image

Alpine-based images for `linux/amd64` and `linux/arm64` are published on [Docker Hub](https://hub.docker.com/r/cyberkoo/yaddnsc). `latest` points to the newest stable release, version tags match GitHub Release tags, and `nightly` follows the latest nightly build:

```bash
docker pull cyberkoo/yaddnsc:latest
docker run -d --name yaddnsc \
  -v /etc/yaddnsc/config.json:/etc/yaddnsc/config.json:ro \
  cyberkoo/yaddnsc:latest
```

For development builds, pull `cyberkoo/yaddnsc:nightly`. To build the image locally from the root Dockerfile, run `docker build -t yaddnsc .`.

The image uses `yaddnsc` as its entrypoint and defaults to `run -c /etc/yaddnsc/config.json`.

## Quick Start

Create `config.json`, validate it, and start the client:

```bash
yaddnsc config test
yaddnsc run
```

Here is a minimal Cloudflare configuration:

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

Every built-in driver except Route 53 updates an existing record. Create the record at your provider first, then copy its IDs (`zone_id`, `record_id`, etc.) into `driver_params`. See [DRIVERS.md](DRIVERS.md) for each driver's parameters.

## Command-Line Usage

```bash
# Start the update loop (reads ./config.json by default)
yaddnsc run

# Use a custom config file with debug logging
yaddnsc -d run -c /etc/yaddnsc/config.json

# Set the global log level explicitly (overrides -d; trace requires
# -DYADDNSC_ENABLE_TRACE=ON at build time)
yaddnsc --log-level=trace run

# Validate config; -q hides the success message
yaddnsc config test -q

# Inspect config, drivers, interfaces, and resolver settings
yaddnsc config show
yaddnsc driver list
yaddnsc driver info <name>
yaddnsc interface list
yaddnsc interface ip <name>
yaddnsc dns resolver

# Run a single DNS lookup
yaddnsc dns resolve <hostname> --type A

# Global log options work with diagnostic commands too
yaddnsc --log-level=debug dns resolve <hostname> --type A

# Print build info or version
yaddnsc info
yaddnsc --version
```

`-c/--config` belongs to each subcommand (`run`, `config test`, `config show`, `driver list`, `driver info`, `dns resolve`, `dns resolver`), so put it after the subcommand name. `interface` and `info` do not read a config file.

`-d/--debug` and `--log-level` are global options and must come before the subcommand. When both are passed, `--log-level` wins. Logs go to `stderr` so `stdout` only contains command output. `run` defaults to `info`, diagnostic commands default to `warn`, and `config test -q` turns logging off even if either flag is set. If you pass `--log-level=trace` to a build compiled without `-DYADDNSC_ENABLE_TRACE=ON`, yaddnsc prints a warning saying infrastructure and loop trace logs were compiled out.

Commands exit non-zero on error. The only exception is `dns resolve`: a failed or empty DNS lookup prints the result and still exits 0. Usage errors, bad configs, and resolver initialization failures still exit non-zero.

Packages and `cmake --install` install shell completions for bash, zsh, and fish. Restart your shell if they do not show up right away.

## Configuration

yaddnsc reads `./config.json` unless you pass `-c`:

```bash
yaddnsc run -c /etc/yaddnsc/config.json
yaddnsc config test -c /etc/yaddnsc/config.json -q
```

Because `-c` belongs to the leaf commands, `yaddnsc config -c ... test` is invalid (`config` is just a command group).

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

The config format broke compatibility during the 1.0.0 alpha series. See [CHANGELOG.md](CHANGELOG.md) for the migration table, then run `yaddnsc config test -c /etc/yaddnsc/config.json` before starting the client.

### Field Reference

| Object | Field | Description |
|---|---|---|
| `drivers` | `driver_dir` | Directory to search for driver modules. Defaults to the installed driver directory. |
| `drivers` | `auto_discover` | Load every driver module in `driver_dir`. Ignores `load` when enabled. |
| `drivers` | `load` | Explicit list of driver files to load, such as `["cloudflare.so"]`. Loading failure is fatal. |
| `resolver` | `use_custom_servers` | Use `servers` below instead of the built-in default. See [DNS Resolver](#dns-resolver). |
| `resolver` | `servers` | DNS server list. Required when `use_custom_servers` is `true`. |
| `resolver` | `strategy` | `concurrent` (default), `fallback`, or `shuffle`. |
| (top level) | `bootstrap_dns` | IP literal used to resolve hostnames for DoH/DoT/DoQ servers, `http` IP sources, and driver API endpoints. Defaults to `/etc/resolv.conf` nameservers. See [DNS Resolver](#dns-resolver). |
| `domains[]` | `name` | Domain name to manage, such as `example.com`. |
| `domains[]` | `update_interval` | Update interval in seconds. Defaults to a minimum of 60; configurable at build time with `-DYADDNSC_MIN_UPDATE_INTERVAL=...`. |
| `domains[]` | `force_update` | Force an update every N seconds without checking DNS first. Resets after a successful forced update; failures retry on subsequent cycles. `0` (default) disables it. Otherwise must be at least `update_interval`. |
| `domains[]` | `driver` | Driver module name for this domain. |
| `domains[]` | `subdomains` | Records to manage under this domain (at least one). |
| `subdomains[]` | `name` | Record label. Use `@` for the domain apex. |
| `subdomains[]` | `type` | `a` (default) or `aaaa`. Any other value is rejected when parsing the config. |
| `subdomains[]` | `ip_source` | `interface`, `http`, or `mdns`. See [IP Address Sources](#ip-address-sources). |
| `subdomains[]` | `ip_source_param` | URL for `http` or hostname for `mdns`. Unused by `interface`. |
| `subdomains[]` | `interface` | Network interface name. Required for `interface`; optional for `http` and `mdns`. |
| `subdomains[]` | `update_interval` | Per-record interval in seconds. `0` (default) inherits from the domain. |
| `subdomains[]` | `allow_ula` | Accept IPv6 unique-local addresses (`fc00::/7`) from any IP source. Default `false`. |
| `subdomains[]` | `allow_local_link` | Accept IPv6 link-local addresses (`fe80::/10`) from any IP source. Default `false`. |
| `subdomains[]` | `driver_params` | Driver-specific parameters (subdomain level only). See [DRIVERS.md](DRIVERS.md). |

### Update Comparison

Unless forced, yaddnsc skips an update only when DNS returns records of the configured type and every returned address matches the local IP. Lookup failures or missing records still trigger an update. If DNS returns multiple different addresses, yaddnsc may attempt an update on every cycle even if the target record is already up to date.

### Credentials

`driver_params` usually holds API tokens or keys. Keep the config file out of version control, restrict its permissions, and grant each token only the permissions it needs:

```bash
chmod 600 /etc/yaddnsc/config.json
```

To avoid leaking credentials, `config show` replaces any `driver_params` value whose key contains `token`, `password`, `secret`, or `key` (case-insensitive) with `"***"`, and masks URL credentials (`scheme://user:pass@host` becomes `scheme://***@host`) in resolver addresses and `ip_source_param`. The file on disk is not modified.

## IP Address Sources

### `interface`

Reads an address from the network interface named in `interface` (required for this source). `a` records pick an IPv4 address; `aaaa` records pick an IPv6 address. Unique-local and link-local IPv6 addresses are ignored unless `allow_ula` or `allow_local_link` is enabled. On Linux and macOS, IPv6 selection checks kernel address flags, skips tentative, DAD-failed, and deprecated addresses, and prefers stable addresses over temporary privacy addresses.

### `http`

Requests the URL in `ip_source_param` and parses the response body as a bare IP address. HTTPS is recommended. URLs containing whitespace or control characters fail validation. The optional `interface` field binds the outgoing request to that interface, subject to system routing and permissions.

### `mdns`

Resolves the hostname in `ip_source_param` over multicast DNS. The name must end in `.local`, and only `a` and `aaaa` records are supported. This works only on the local LAN and usually fails inside containers, over VPNs, or on cloud networks. The optional `interface` field selects the query interface and may be needed for IPv6.

## DNS Resolver

Without custom servers, yaddnsc queries `1.1.1.1:53` (changeable at build time with `-DYADDNSC_DEFAULT_DNS_SERVER=...` and `-DYADDNSC_DEFAULT_DNS_PORT=...`).

Setting `use_custom_servers` to `true` replaces the built-in server with `servers`. An empty `servers` list fails validation in `run`, `config test`, and `dns resolve`. When `use_custom_servers` is `false`, `servers` is ignored.

Each server's `address` format picks the protocol:

| Format | Protocol | Port |
|---|---|---|
| Bare IPv4 or IPv6 literal | DNS over UDP, falling back to TCP | Entry `port` (default 53) |
| `https://host/path` | DNS-over-HTTPS | From URI, default 443 |
| `tls://host[:port]` | DNS-over-TLS | From URI, default 853 |
| `quic://host[:port]` | DNS-over-QUIC (RFC 9250; auto-enabled with OpenSSL 3.2+ QUIC support) | From URI, default 853 |

For URI formats, the entry's `port` field is ignored and `:0` is rejected. IPv6 literals work bare (`2606:4700:4700::1111`) or bracketed (`[2606:4700:4700::1111]`). Bare addresses accept IP literals only (no hostname, embedded port, path, or query), since the UDP/TCP resolver connects directly to that IP and the entry's non-zero `port`. DoT and DoQ addresses cannot include a path, query, or fragment, and DoQ rejects port 53. Whitespace and control characters in server addresses fail validation.

With multiple servers configured, `strategy` sets the query order:

| Strategy | Behavior |
|---|---|
| `concurrent` | Queries up to three servers at once, starts the next when one fails, and uses the first valid answer. |
| `fallback` | Queries servers in order. |
| `shuffle` | Shuffles the server list on each query and tries them in order. |

If a server fails or returns no records, yaddnsc keeps trying the rest and uses the first usable answer.

### Hostname resolution (bootstrap DNS)

yaddnsc never calls `getaddrinfo`, so it ignores the system resolver, `/etc/hosts`, and NSS. IP literals connect directly. Hostnames for DoH/DoT/DoQ servers, `http` IP sources, and driver API endpoints are resolved with the built-in UDP/TCP DNS resolver using `bootstrap_dns` if set, or the `nameserver` entries from `/etc/resolv.conf` otherwise. If neither provides a server, hostname requests fail immediately at connect time while IP literals keep working. Names in `/etc/hosts` will not resolve; use an IP literal instead.

## TLS and CA Certificates

Server certificate verification is always on and cannot be disabled. yaddnsc looks for a CA bundle file in this order: `SSL_CERT_FILE`, OpenSSL's default location, and standard OS paths. If no bundle file is found, it loads colon-separated directories from `SSL_CERT_DIR` (if set) or OpenSSL's default certificate directory. If an explicitly configured directory is invalid, yaddnsc fails immediately instead of falling back to another trust source. If no usable certificate source is found, TLS connections fail. To trust extra certificates, merge them into one PEM file and point `SSL_CERT_FILE` at it:

```bash
export SSL_CERT_FILE=/etc/ssl/private/company-ca-bundle.pem
yaddnsc run
```

## Running as a Service

CMake installs a systemd unit when systemd development files are detected, and the DEB and RPM packages always include it. The unit checks the config before starting, restarts on failure, logs to the journal, and runs as a restricted `DynamicUser`.

```bash
yaddnsc config test -c /etc/yaddnsc/config.json
sudo systemctl daemon-reload
sudo systemctl enable --now yaddnsc
sudo systemctl status yaddnsc
journalctl -u yaddnsc
```

The unit defaults to `/etc/yaddnsc/config.json`. To override it, set `YADDNSC_CONFIG` in `/etc/yaddnsc/default/yaddnsc`. Make sure the config file is readable by the dynamic user without making it world-readable.

### OpenRC on Alpine

The optional `yaddnsc-openrc` package installs an OpenRC service configured through `/etc/conf.d/yaddnsc`.

```bash
sudo rc-update add yaddnsc default
sudo rc-service yaddnsc start
sudo rc-service yaddnsc status
```

## Troubleshooting

| Symptom | What to check |
|---|---|
| Driver not found | Run `yaddnsc driver list`. Check `driver_dir` and confirm the driver `.so` is installed. |
| Invalid config | Run `yaddnsc config test` to see the validation error. |
| DNS lookup fails | Run `yaddnsc dns resolver`. Check server addresses, ports, and firewall rules. |
| HTTP source fails | Check that the URL is reachable over HTTPS and returns only an IP address. |
| TLS verification fails | Check system clock, CA bundle, and `SSL_CERT_FILE`. |
| mDNS returns nothing | Check the `.local` name, multicast routing, and selected `interface`. |
| Service fails to start | Check `systemctl status yaddnsc` and `journalctl -u yaddnsc`. |
| Driver rejected after upgrade | On an ABI major mismatch, rebuild the driver against the matching SDK. If the plugin requires a newer minor, upgrade yaddnsc or rebuild against an older SDK. |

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

MIT License. See [LICENSE](LICENSE).
