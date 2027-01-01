# yaddnsc — Yet Another Dynamic DNS Client

[![许可证：MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![CI](https://github.com/CyberKoo/yaddnsc/actions/workflows/ci.yml/badge.svg)](https://github.com/CyberKoo/yaddnsc)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/23)
[![codecov](https://codecov.io/github/CyberKoo/yaddnsc/graph/badge.svg?token=OA6OJQ3MN6)](https://codecov.io/github/CyberKoo/yaddnsc)
![Linux](https://img.shields.io/badge/Linux-glibc%20%7C%20musl-FCC624?logo=linux&logoColor=black)
![macOS](https://img.shields.io/badge/macOS-arm64-000000?logo=apple)

> **状态：** 稳定版，最新版本见 [GitHub Releases](https://github.com/CyberKoo/yaddnsc/releases)。`master` 对应已发布版本，`dev` 汇集下一版本的改动，`v0.x` 用于兼容旧工具链。驱动插件 C ABI 稳定在 **v1.1**，基于 ABI 1.0 构建的插件可在任意 ABI 1.x 宿主上直接加载。新驱动请使用异步执行组，兼容规则与入口说明见[插件 ABI 契约](docs/plugin-abi.md)和[自定义驱动](docs/custom-drivers.md#entry-points)。

yaddnsc 是一个动态 DNS 客户端。它会定期从本地网卡、HTTP(S) 接口或 mDNS 获取每条记录的 IP 地址，并和 DNS 当前解析结果比对。地址不一致时，通过对应的服务商驱动提交更新。一份 JSON 配置文件可同时管理多个域名，每条记录都能单独设置类型、IP 来源和更新间隔。

## 目录

- [功能特性](#功能特性)
- [安装](#安装)
- [快速开始](#快速开始)
- [命令行用法](#命令行用法)
- [配置文件](#配置文件)
- [IP 地址来源](#ip-地址来源)
- [DNS 解析器](#dns-解析器)
- [TLS 与 CA 证书](#tls-与-ca-证书)
- [以服务方式运行](#以服务方式运行)
- [故障排查](#故障排查)
- [其他文档](#其他文档)
- [许可证](#许可证)

## 功能特性

- 支持多域名和多条 A / AAAA 记录，每条记录单独配置 IP 来源和更新频率。
- 可按域名开启定期强制更新，上游报错或限流时自动延后重试。
- 支持从本地网卡、HTTP(S) 接口和局域网 mDNS 获取 IP。
- 支持通过 UDP/TCP、DoH、DoT 和 DoQ 查询 DNS，多台服务器可并发查询或按序回退。
- 内置 12 家常见 DNS 服务商驱动，也可加载第三方插件。
- 自带配置校验、网卡查看和 DNS 查询等诊断子命令。
- 提供 Linux 发行版安装包、Docker 镜像和 systemd / OpenRC 服务，同时支持 macOS。

各服务商驱动和参数说明见 [DRIVERS_CN.md](DRIVERS_CN.md)（[English](DRIVERS.md)）。

## 安装

可以从 [GitHub Releases](https://github.com/CyberKoo/yaddnsc/releases) 下载预编译安装包，也可以尝试持续更新的 [Nightly 预发布版](https://github.com/CyberKoo/yaddnsc/releases/tag/nightly)。此外也支持源码编译、打包 DEB/RPM/APK 或使用容器镜像。

### 从源码构建

依赖要求：

- CMake 3.28 或更高版本
- OpenSSL 3.0 或更高版本（使用 DNS-over-QUIC 需 OpenSSL 3.2+ 且开启 QUIC 支持）
- 支持 C++23 的编译器：GCC 14+、Clang 19+ 或 Apple Clang 15+
- 64 位目标平台（8 字节指针）
- libxml2（可选，构建 `namecheap` 和 `route53` 驱动时需要）

其余依赖由 CMake 自动拉取。

Debian/Ubuntu（以 Ubuntu 24.04 为例）：

```bash
sudo apt install build-essential gcc-14 g++-14 cmake git pkg-config libssl-dev
```

macOS：

```bash
brew install cmake pkg-config openssl@3
```

配置、编译并安装。在 Ubuntu 24.04 上，可在配置命令前加上 `CC=gcc-14 CXX=g++-14` 以指定 GCC 14：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
sudo cmake --install build
```

不指定 `CMAKE_BUILD_TYPE` 时默认构建 `Debug`，生产环境请传入 `Release`。安装后可执行文件位于 `<prefix>/bin/yaddnsc`，驱动目录为 `<prefix>/lib/yaddnsc/drivers`，示例配置位于 `<sysconfdir>/yaddnsc/config.json`。可通过 `-DCMAKE_INSTALL_PREFIX=...` 修改安装前缀。

### Debian 软件包

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DYADDNSC_ENABLE_DEB=ON
cmake --build build --parallel
cpack --config build/CPackConfig.cmake -G DEB
```

指定 `-DCMAKE_INSTALL_PREFIX=/usr` 时，GNUInstallDirs 会使用发行版的 multiarch 库目录（例如 Debian/Ubuntu 的 `lib/x86_64-linux-gnu`）。无论前缀如何设置，二进制内置的默认驱动目录都会和打包安装路径保持一致。

也可以运行 `docker/build-deb.sh` 在 Debian 或 Ubuntu 容器内打包（默认 Ubuntu 24.04），产物输出到 `deb-out/`，参数说明见脚本头部注释。

### RPM 软件包

Fedora 和 openSUSE 的 RPM 构建会生成 `yaddnsc`（客户端与内置驱动）和 `yaddnsc-devel`（插件 SDK）。升级时会保留修改过的 `config.json`，运行时包自带 systemd 服务单元。构建方法见 [RPM 软件包构建](docs/development.md#rpm-package-build)。

### Alpine 软件包

Alpine 构建会生成 `yaddnsc`（客户端与驱动）、`yaddnsc-dev`（插件 SDK）以及可选的 `yaddnsc-openrc` 服务包。升级时会保留修改过的配置。构建方法见 [APK 软件包构建](docs/development.md#apk-package-build)。

### 容器镜像

[Docker Hub](https://hub.docker.com/r/cyberkoo/yaddnsc) 提供基于 Alpine 的 `linux/amd64` 和 `linux/arm64` 镜像。`latest` 指向最新稳定版，版本标签与 GitHub Release 标签一致，`nightly` 跟踪最新 nightly 构建：

```bash
docker pull cyberkoo/yaddnsc:latest
docker run -d --name yaddnsc \
  -v /etc/yaddnsc/config.json:/etc/yaddnsc/config.json:ro \
  cyberkoo/yaddnsc:latest
```

开发版请拉取 `cyberkoo/yaddnsc:nightly`。如需用根目录的 Dockerfile 本地构建，执行 `docker build -t yaddnsc .`。

镜像入口为 `yaddnsc`，默认参数是 `run -c /etc/yaddnsc/config.json`。

## 快速开始

创建 `config.json`，先校验，再启动：

```bash
yaddnsc config test
yaddnsc run
```

使用 Cloudflare 驱动的最简配置如下：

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

除 Route 53 外，所有内置驱动都只更新已有记录。请先在服务商后台创建记录，再把 `zone_id`、`record_id` 等标识填入 `driver_params`。各驱动参数详见 [DRIVERS_CN.md](DRIVERS_CN.md)。

## 命令行用法

```bash
# 启动更新循环（默认读取 ./config.json）
yaddnsc run

# 指定配置文件并开启调试日志
yaddnsc -d run -c /etc/yaddnsc/config.json

# 显式指定全局日志级别（优先于 -d；trace 需要在构建时开启
# -DYADDNSC_ENABLE_TRACE=ON）
yaddnsc --log-level=trace run

# 校验配置；-q 隐藏成功提示
yaddnsc config test -q

# 查看配置、驱动、网卡和解析器信息
yaddnsc config show
yaddnsc driver list
yaddnsc driver info <name>
yaddnsc interface list
yaddnsc interface ip <name>
yaddnsc dns resolver

# 执行一次 DNS 查询
yaddnsc dns resolve <hostname> --type A

# 全局日志选项同样适用于诊断子命令
yaddnsc --log-level=debug dns resolve <hostname> --type A

# 查看构建信息或版本号
yaddnsc info
yaddnsc --version
```

`-c/--config` 属于各子命令（`run`、`config test`、`config show`、`driver list`、`driver info`、`dns resolve`、`dns resolver`），必须写在子命令后面。`interface` 和 `info` 不读取配置文件。

`-d/--debug` 和 `--log-level` 是全局选项，必须写在子命令前面，同时指定时以 `--log-level` 为准。诊断日志输出到 `stderr`，保证 `stdout` 只有命令结果。`run` 默认级别为 `info`，诊断子命令默认为 `warn`；`config test -q` 会直接关闭日志，不受这两个选项影响。若构建时未开启 `-DYADDNSC_ENABLE_TRACE=ON`，传入 `--log-level=trace` 会打印警告，提示基础设施和事件循环的 TRACE 日志已在编译期剔除。

命令出错时返回非零退出码。唯一例外是 `dns resolve`：DNS 查询失败或无记录会打印结果并仍返回 0；用法错误、配置错误或解析器初始化失败仍返回非零退出码。

安装包和 `cmake --install` 会自动安装 bash、zsh、fish 的补全脚本。若未立即生效，重开一个 shell 即可。

## 配置文件

未传 `-c` 时，yaddnsc 默认读取 `./config.json`：

```bash
yaddnsc run -c /etc/yaddnsc/config.json
yaddnsc config test -c /etc/yaddnsc/config.json -q
```

`-c` 只挂在具体的叶子命令下，`config` 只是命令分组，因此 `yaddnsc config -c ... test` 会报错。

### 配置结构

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

配置格式在 1.0.0 alpha 阶段有过不兼容变更。迁移对照见 [CHANGELOG.md](CHANGELOG.md)，改完后先执行 `yaddnsc config test -c /etc/yaddnsc/config.json` 校验，再启动客户端。

### 字段说明

| 对象 | 字段 | 说明 |
|---|---|---|
| `drivers` | `driver_dir` | 驱动模块搜索目录，默认使用安装时的驱动目录。 |
| `drivers` | `auto_discover` | 自动加载 `driver_dir` 中的全部驱动模块。开启后忽略 `load`。 |
| `drivers` | `load` | 手动指定要加载的驱动文件列表，例如 `["cloudflare.so"]`。加载失败会直接退出。 |
| `resolver` | `use_custom_servers` | 是否用下方 `servers` 替代内置默认服务器，见 [DNS 解析器](#dns-解析器)。 |
| `resolver` | `servers` | DNS 服务器列表；`use_custom_servers` 为 `true` 时必填。 |
| `resolver` | `strategy` | `concurrent`（默认）、`fallback` 或 `shuffle`。 |
| （顶层） | `bootstrap_dns` | 用于解析 DoH/DoT/DoQ 服务器、`http` IP 来源和驱动 API 域名的 bootstrap DNS（仅限 IP 地址）。默认读取 `/etc/resolv.conf` 中的 nameserver，见 [DNS 解析器](#dns-解析器)。 |
| `domains[]` | `name` | 要管理的域名，例如 `example.com`。 |
| `domains[]` | `update_interval` | 更新间隔（秒）。默认最小值为 60，可在构建时用 `-DYADDNSC_MIN_UPDATE_INTERVAL=...` 调整。 |
| `domains[]` | `force_update` | 强制更新间隔（秒）。到期后跳过 DNS 比对直接更新；成功后重新计时，失败则后续周期继续重试。`0`（默认）为关闭，非零时不能小于 `update_interval`。 |
| `domains[]` | `driver` | 该域名使用的驱动名。 |
| `domains[]` | `subdomains` | 该域名下要管理的记录列表，至少需要一条。 |
| `subdomains[]` | `name` | 记录主机名，`@` 表示根域名。 |
| `subdomains[]` | `type` | `a`（默认）或 `aaaa`，其他值在解析配置时直接报错。 |
| `subdomains[]` | `ip_source` | `interface`、`http` 或 `mdns`，见 [IP 地址来源](#ip-地址来源)。 |
| `subdomains[]` | `ip_source_param` | `http` 来源填 URL，`mdns` 来源填主机名；`interface` 不使用此字段。 |
| `subdomains[]` | `interface` | 网卡名。`interface` 来源必填，`http` 和 `mdns` 可选。 |
| `subdomains[]` | `update_interval` | 单条记录的更新间隔（秒）。`0`（默认）继承域名级设置。 |
| `subdomains[]` | `allow_ula` | 允许接受 IPv6 唯一本地地址（`fc00::/7`），对所有 IP 来源生效。默认 `false`。 |
| `subdomains[]` | `allow_local_link` | 允许接受 IPv6 链路本地地址（`fe80::/10`），对所有 IP 来源生效。默认 `false`。 |
| `subdomains[]` | `driver_params` | 驱动专有参数（仅限子域名级别），见 [DRIVERS_CN.md](DRIVERS_CN.md)。 |

### 更新比对

除非触发强制更新，只有 DNS 查到对应类型的记录且所有地址都与本地 IP 一致时，才会跳过本次更新。查询失败或记录不存在时仍会推送更新。如果 DNS 返回多个不同地址，即使目标记录已经正确，也可能每个周期都尝试更新。

### 凭据保护

`driver_params` 通常包含 API 令牌或密钥。请不要把配置文件提交到版本库，限制文件权限，并且只给令牌分配所需的最小权限：

```bash
chmod 600 /etc/yaddnsc/config.json
```

为避免泄露凭据，`config show` 会将 `driver_params` 中键名包含 `token`、`password`、`secret` 或 `key`（不区分大小写）的值替换为 `"***"`，并隐藏解析器地址和 `ip_source_param` 中 URL 内嵌的账号密码（`scheme://user:pass@host` 显示为 `scheme://***@host`）。磁盘上的配置文件本身不会被修改。

## IP 地址来源

### `interface`

从 `interface` 字段指定的本地网卡读取地址（此来源下 `interface` 必填）。`a` 记录取 IPv4，`aaaa` 记录取 IPv6。默认跳过 IPv6 唯一本地地址和链路本地地址，除非开启 `allow_ula` 或 `allow_local_link`。在 Linux 和 macOS 上，IPv6 选址还会读取内核标志，跳过尚未完成地址检测、DAD 失败和已弃用的地址，并优先选择稳定地址而非临时隐私地址。

### `http`

请求 `ip_source_param` 中的 URL，把响应正文按纯文本 IP 地址解析。建议使用 HTTPS。URL 里包含空白字符或控制字符会在校验时报错。可选的 `interface` 字段会把出站请求绑定到指定网卡，具体效果受系统路由和权限限制。

### `mdns`

通过 mDNS 解析 `ip_source_param` 中的主机名。主机名必须以 `.local` 结尾，且只支持 `a` 和 `aaaa` 记录。该方式依赖局域网组播，在容器、VPN 隧道和云环境中通常不可用。可选的 `interface` 字段用于指定查询网卡，IPv6 场景下可能需要显式填写。

## DNS 解析器

未配置自定义服务器时，默认查询 `1.1.1.1:53`（构建时可通过 `-DYADDNSC_DEFAULT_DNS_SERVER=...` 和 `-DYADDNSC_DEFAULT_DNS_PORT=...` 修改）。

将 `use_custom_servers` 设为 `true` 后，将使用 `servers` 列表替代内置默认服务器。如果 `servers` 为空，`run`、`config test` 和 `dns resolve` 都会校验失败。`use_custom_servers` 为 `false` 时忽略 `servers`。

每项的 `address` 格式决定了使用的协议：

| 格式 | 协议 | 端口 |
|---|---|---|
| 纯 IPv4 或 IPv6 地址 | DNS over UDP（必要时回退 TCP） | 该项的 `port`（默认 53） |
| `https://host/path` | DNS-over-HTTPS | 取自 URI，默认 443 |
| `tls://host[:port]` | DNS-over-TLS | 取自 URI，默认 853 |
| `quic://host[:port]` | DNS-over-QUIC（RFC 9250；OpenSSL 3.2+ 开启 QUIC 时自动支持） | 取自 URI，默认 853 |

URI 格式会忽略条目里的 `port` 字段，显式写 `:0` 会被拒绝。IPv6 地址可裸写（`2606:4700:4700::1111`）或加方括号（`[2606:4700:4700::1111]`）。纯 IP 形式只接受 IP 地址本身，不允许填主机名、端口、路径或查询参数，UDP/TCP 解析器会直接连接该 IP 和条目的非零 `port`。DoT 和 DoQ 地址不能带路径、查询参数或 `#` 锚点，DoQ 也不允许使用 53 端口。服务器地址中不允许出现空白字符或控制字符。

配置多台服务器时，由 `strategy` 决定查询顺序：

| 策略 | 行为 |
|---|---|
| `concurrent` | 最多同时向 3 台服务器发起查询，有服务器失败时立即补发下一台，取最先返回的有效结果。 |
| `fallback` | 按配置顺序逐台查询。 |
| `shuffle` | 每次查询先打乱顺序，再逐台查询。 |

如果某台服务器失败或未查到记录，会继续尝试其余服务器，并采用最先返回的可用结果。

### 主机名解析（bootstrap DNS）

yaddnsc 不调用 `getaddrinfo`，也不读取系统解析器、`/etc/hosts` 和 NSS。IP 地址直接连接；DoH/DoT/DoQ 服务器、`http` IP 来源和驱动 API 地址中的主机名，都会通过内置 UDP/TCP 解析器经 bootstrap DNS 解析，优先用 `bootstrap_dns`，否则用 `/etc/resolv.conf` 里的 `nameserver`。如果两者都没有可用服务器，带主机名的请求会在连接阶段直接报错失败，IP 地址不受影响。因为不读 `/etc/hosts`，其中定义的本地主机名不会生效，请直接填对应 IP。

## TLS 与 CA 证书

TLS 服务端证书校验始终开启，无法关闭。查找 CA 证书包的顺序为：`SSL_CERT_FILE` 环境变量、OpenSSL 默认路径、系统常见证书路径。若未找到证书包文件，则在设置了 `SSL_CERT_DIR` 时加载其中以冒号分隔的目录，否则加载 OpenSSL 默认证书目录。显式指定的目录无效时会直接报错，不会回退到其他来源；没有任何可用证书目录时 TLS 连接失败。如需信任额外证书，请将其合并为一个 PEM 文件并通过 `SSL_CERT_FILE` 指定：

```bash
export SSL_CERT_FILE=/etc/ssl/private/company-ca-bundle.pem
yaddnsc run
```

## 以服务方式运行

CMake 检测到 systemd 开发文件时会安装 systemd 单元，DEB 和 RPM 包默认包含该单元。服务启动前会先校验配置，异常退出时自动重启，日志写入 journal，并以受限权限的动态用户（`DynamicUser`）运行。

```bash
yaddnsc config test -c /etc/yaddnsc/config.json
sudo systemctl daemon-reload
sudo systemctl enable --now yaddnsc
sudo systemctl status yaddnsc
journalctl -u yaddnsc
```

单元默认读取 `/etc/yaddnsc/config.json`。如需指定其他路径，可在 `/etc/yaddnsc/default/yaddnsc` 中设置 `YADDNSC_CONFIG`。配置文件需允许该动态用户读取，同时不要对所有用户开放读取权限。

### Alpine 上的 OpenRC

可选的 `yaddnsc-openrc` 包会安装 OpenRC 服务，配置文件路径在 `/etc/conf.d/yaddnsc` 中设置。

```bash
sudo rc-update add yaddnsc default
sudo rc-service yaddnsc start
sudo rc-service yaddnsc status
```

## 故障排查

| 现象 | 排查方向 |
|---|---|
| 找不到驱动 | 运行 `yaddnsc driver list`，检查 `driver_dir` 和驱动 `.so` 是否已安装。 |
| 配置校验失败 | 运行 `yaddnsc config test` 查看具体报错。 |
| DNS 查询失败 | 运行 `yaddnsc dns resolver`，检查服务器地址、端口和防火墙规则。 |
| HTTP 来源失败 | 确认 URL 可通过 HTTPS 访问，且响应只包含纯文本 IP 地址。 |
| TLS 校验失败 | 检查系统时间、CA 证书包和 `SSL_CERT_FILE`。 |
| mDNS 查不到结果 | 检查 `.local` 名称、组播网络和所选 `interface`。 |
| 服务启动失败 | 查看 `systemctl status yaddnsc` 和 `journalctl -u yaddnsc`。 |
| 升级后驱动加载被拒 | ABI major 不一致时，用对应版本的 SDK 重新编译驱动；插件要求的 minor 高于宿主时，升级 yaddnsc 或换用兼容旧宿主的 SDK 重编。 |

## 其他文档

- [DNS 服务商驱动](DRIVERS_CN.md)
- [自定义驱动与 ABI 兼容性](docs/custom-drivers.md)
- [插件 ABI 契约](docs/plugin-abi.md)
- [开发与构建](docs/development.md)
- [测试与覆盖率](docs/testing.md)
- [CI 与静态分析](docs/ci.md)
- [架构说明](docs/architecture.md)
- [并发与 I/O 模型](docs/concurrency.md)
- [文档索引](docs/README.md)

## 许可证

基于 MIT 许可证开源，详见 [LICENSE](LICENSE)。
