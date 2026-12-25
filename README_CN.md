# yaddnsc — Yet Another Dynamic DNS Client

[![许可证：MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![CI](https://github.com/CyberKoo/yaddnsc/actions/workflows/ci.yml/badge.svg)](https://github.com/CyberKoo/yaddnsc)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/23)
[![codecov](https://codecov.io/github/CyberKoo/yaddnsc/graph/badge.svg?token=OA6OJQ3MN6)](https://codecov.io/github/CyberKoo/yaddnsc)
![Linux](https://img.shields.io/badge/Linux-glibc%20%7C%20musl-FCC624?logo=linux&logoColor=black)
![macOS](https://img.shields.io/badge/macOS-arm64-000000?logo=apple)

> **发布状态：** 稳定版，最新版本见 [GitHub Releases](https://github.com/CyberKoo/yaddnsc/releases)。`master` 分支对应已发布版本，`dev` 分支汇集面向下一版本的变更，`v0.x` 分支继续支持旧工具链。驱动插件 ABI 为 v1，当前版本 1.1；1.0 的类型布局**自 1.0.0 正式版起保持稳定**：基于 ABI 1.0 构建的插件可在任何实现 ABI 1.x 的宿主上加载运行。1.0 的类型冻结于 1.0.0-alpha.5，基于 alpha.1–alpha.4 构建的插件早于冻结点，必须重新编译。1.1 新增了异步执行组和可选的日志级别查询，两者都只是追加，不移动任何既有偏移。**新驱动请基于异步执行组编写**；同步执行组在整个 ABI 1.x 周期内保持完整支持，只是不再作为新代码的推荐路径（见[自定义驱动](docs/custom-drivers.md#entry-points)）。major 相同且插件 minor 不高于宿主 minor 时可以加载；major 不同表示插件面向另一代 ABI 构建，插件要求更高的 minor 时请升级 yaddnsc。

yaddnsc 是一个动态 DNS 客户端。它按配置周期性地获取每条记录的 IP 地址——来源可以是本地网络接口、HTTP(S) 端点或组播 DNS——并与 DNS 中当前发布的地址进行比对；两者不一致时，通过对应服务商的驱动提交更新。全部域名由一份 JSON 配置文件管理，每条记录可以独立设置记录类型、地址来源与更新间隔。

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

- 通过一份 JSON 配置管理多个域名与多条记录。
- 每条记录可独立设置记录类型（A/AAAA）、地址来源与更新间隔；每个域名还可配置周期性的强制更新。
- 地址来源包括本地网络接口、HTTP(S) 端点与 mDNS。
- 随附十二个以可加载模块形式提供的服务商驱动；亦可基于随安装的 SDK 开发第三方驱动。
- DNS 解析支持 UDP/TCP、DNS-over-HTTPS 与 DNS-over-TLS，并提供并发、回退、随机三种查询策略。
- 更新循环启动前校验配置、驱动是否已加载以及所引用的网络接口是否存在；此外 `config test` 还会通过插件 ABI 校验每条记录的 `driver_params`。
- 收到 SIGINT/SIGTERM 后执行有序退出，并取消进行中的网络请求。
- 支持 Linux（glibc 与 musl）及 macOS（arm64）。

各驱动的参数与凭据要求见 [DRIVERS_CN.md](DRIVERS_CN.md)（[English](DRIVERS.md)）。

## 安装

预编译软件包可在 [GitHub Releases](https://github.com/CyberKoo/yaddnsc/releases) 获取，包括持续更新的 [Nightly 预发布版本](https://github.com/CyberKoo/yaddnsc/releases/tag/nightly)。也可以从源码构建、生成 Debian、RPM 或 Alpine 软件包，或构建容器镜像。

### 从源码构建

构建要求：

- CMake 3.28 或更高版本
- OpenSSL 3.0 或更高版本
- 支持 C++23 的编译器：GCC 14+、Clang 19+ 或 Apple Clang 15+
- 64 位目标平台（指针宽度 8 字节）
- libxml2（可选；缺失时将不构建 `namecheap` 与 `route53` 驱动）

其余依赖由构建系统自动获取。

Debian/Ubuntu（以 Ubuntu 24.04 为例）：

```bash
sudo apt install build-essential gcc-14 g++-14 cmake pkg-config libssl-dev
```

macOS：

```bash
brew install cmake pkg-config openssl@3
```

配置、构建并安装。在 Ubuntu 24.04 上，请在配置命令前添加 `CC=gcc-14 CXX=g++-14`，显式选择受支持的编译器：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
sudo cmake --install build
```

未指定 `CMAKE_BUILD_TYPE` 时默认采用 Debug 构建，生产环境应显式指定 `Release`。安装布局为：可执行文件位于前缀的 `bin` 目录，驱动模块位于前缀的库目录（默认安装时为 `<prefix>/lib/yaddnsc/drivers`），示例配置位于 `<sysconfdir>/yaddnsc/config.json`。可通过 `-DCMAKE_INSTALL_PREFIX=...` 更改安装前缀。

### Debian 软件包

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DYADDNSC_ENABLE_DEB=ON
cmake --build build --parallel
cpack --config build/CPackConfig.cmake -G DEB
```

将前缀设为 `/usr` 可让 GNUInstallDirs 为打包文件选用发行版的 multiarch 库目录（Debian/Ubuntu 上为 `lib/x86_64-linux-gnu`）；无论前缀如何，编译进二进制的默认驱动目录都与软件包内的实际位置一致。

也可以使用 `docker/build-deb.sh` 在 Debian 或 Ubuntu 容器内完成构建（默认 Ubuntu 24.04），产物输出至 `deb-out/`；可用选项请参阅脚本头部注释。

### RPM 软件包

Fedora 和 openSUSE 的 RPM 构建提供用于客户端及内置驱动的 `yaddnsc`，以及用于插件开发的 `yaddnsc-devel`。运行时软件包在升级时会保留已修改的 `config.json`，并包含 systemd 集成。软件包构建方法见 [RPM 软件包构建](docs/development.md#rpm-package-build)。

### Alpine 软件包

Alpine 构建提供用于客户端及驱动的 `yaddnsc`、用于插件开发的 `yaddnsc-dev`，以及可选的 `yaddnsc-openrc` 服务软件包。升级时会保留已修改的配置。构建方法见 [APK 软件包构建](docs/development.md#apk-package-build)。

### 容器镜像

[Docker Hub](https://hub.docker.com/r/cyberkoo/yaddnsc) 提供基于 Alpine 的 `linux/amd64` 和 `linux/arm64` 预构建镜像。`latest` 跟踪最新稳定版，版本标签与 GitHub Release 的标签一致，`nightly` 跟踪最新 nightly 构建：

```bash
docker pull cyberkoo/yaddnsc:latest
docker run -d --name yaddnsc \
  -v /etc/yaddnsc/config.json:/etc/yaddnsc/config.json:ro \
  cyberkoo/yaddnsc:latest
```

开发版可使用 `docker pull cyberkoo/yaddnsc:nightly`。也可以通过仓库根目录的 Dockerfile 在本地构建镜像：`docker build -t yaddnsc .`。

镜像的入口为 `yaddnsc` 可执行文件，默认命令为 `run -c /etc/yaddnsc/config.json`。

## 快速开始

创建 `config.json`，校验通过后启动客户端：

```bash
yaddnsc config test
yaddnsc run
```

以下为使用 Cloudflare 驱动的最简配置：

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

除 Route 53 外，所有随附驱动仅更新已存在的记录。请先在服务商处创建记录，再将其分配的标识（如 `zone_id`、`record_id`）填入 `driver_params`。各驱动的参数说明见 [DRIVERS_CN.md](DRIVERS_CN.md)。

## 命令行用法

```bash
# 启动更新循环（默认读取 ./config.json）
yaddnsc run

# 指定配置文件并开启调试日志
yaddnsc -d run -c /etc/yaddnsc/config.json

# 显式设置进程级日志级别（优先于 -d）；trace 级别需要以
# -DYADDNSC_ENABLE_TRACE=ON 构建
yaddnsc --log-level=trace run

# 校验配置；-q 抑制成功提示
yaddnsc config test -q

# 查看配置、驱动、网络接口与解析器设置
yaddnsc config show
yaddnsc driver list
yaddnsc driver info <name>
yaddnsc interface list
yaddnsc interface ip <name>
yaddnsc dns resolver

# 执行一次性的 DNS 查询
yaddnsc dns resolve <hostname> --type A

# 进程级日志选项同样适用于诊断命令
yaddnsc --log-level=debug dns resolve <hostname> --type A

# 输出构建信息或版本号
yaddnsc info
yaddnsc --version
```

`-c/--config` 选项定义在具体命令上（`run`、`config test`、`config show`、`driver list`、`driver info`、`dns resolve`、`dns resolver`），因此须置于命令名之后。`interface` 子命令与 `info` 不读取配置文件。

`-d/--debug` 与 `--log-level` 是全局选项，须置于子命令之前。同时指定时，`--log-level` 优先于 `-d`。诊断日志统一输出至 `stderr`，以确保 `stdout` 专用于 CLI 输出。`run` 默认日志级别为 `info`，诊断子命令默认为 `warn`，即使指定了上述选项，`config test -q` 仍会抑制日志输出。若构建时未启用 `-DYADDNSC_ENABLE_TRACE=ON`，传入 `--log-level=trace` 会输出一条警告，提示基础设施与事件循环的 TRACE 日志已在编译期剔除。

命令执行失败时以非零状态退出。`dns resolve` 例外：查询失败仅在输出中报告，退出状态仍为 0；仅用法错误返回非零状态。

安装软件包或执行 `cmake --install` 时会一并安装 bash、zsh 与 fish 的补全文件。若补全未生效，请重新启动 shell 会话。

## 配置文件

未使用 `-c` 指定时，yaddnsc 读取当前目录下的 `./config.json`：

```bash
yaddnsc run -c /etc/yaddnsc/config.json
yaddnsc config test -c /etc/yaddnsc/config.json -q
```

由于 `-c` 属于叶子命令，`yaddnsc config -c ... test` 不是合法用法；`config` 仅为命令分组。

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

配置格式在 1.0.0 alpha 系列中发生过不兼容变更，迁移方式见 [CHANGELOG.md](CHANGELOG.md)。迁移后先执行 `yaddnsc config test -c /etc/yaddnsc/config.json` 校验配置，再启动客户端。

### 字段说明

| 对象 | 字段 | 说明 |
|---|---|---|
| `drivers` | `driver_dir` | 驱动模块的搜索目录；省略时使用安装时确定的驱动目录。 |
| `drivers` | `auto_discover` | 加载 `driver_dir` 中的全部模块；启用后 `load` 列表被忽略。 |
| `drivers` | `load` | 显式指定待加载的模块列表，例如 `["cloudflare.so"]`；模块加载失败属于致命错误。 |
| `resolver` | `use_custom_servers` | 使用下方配置的服务器替代内置默认服务器，详见 [DNS 解析器](#dns-解析器)。 |
| `resolver` | `servers` | DNS 服务器列表；`use_custom_servers` 为 `true` 时必填。 |
| `resolver` | `strategy` | `concurrent`（默认）、`fallback` 或 `shuffle`。 |
| （顶层） | `bootstrap_dns` | bootstrap DNS 服务器（IP 字面量），用于解析所有出站端点的主机名（DoH/DoT 服务器、`http` IP 源 URL、服务商 API 主机）。缺省使用 `/etc/resolv.conf` 的 nameserver。详见 [DNS 解析器](#dns-解析器)。 |
| `domains[]` | `name` | 受管理的域名，例如 `example.com`。 |
| `domains[]` | `update_interval` | 更新间隔，单位秒；不得小于 60，该下限可通过 `-DYADDNSC_MIN_UPDATE_INTERVAL=...` 在构建时调整。 |
| `domains[]` | `force_update` | 强制更新间隔，单位秒；到达该间隔时不与 DNS 比对即推送更新。成功完成强制更新后重新计时；失败时保留待更新状态，后续重试仍执行强制更新。`0`（默认）表示关闭；非零时不得小于 `update_interval`。 |
| `domains[]` | `driver` | 处理该域名的驱动模块名称。 |
| `domains[]` | `subdomains` | 该域名下受管理的记录，至少一条。 |
| `subdomains[]` | `name` | 记录标签；`@` 表示域名顶点（apex）记录。 |
| `subdomains[]` | `type` | `a` 或 `aaaa`；省略时按 `a` 处理。其他值在解析配置时即被拒绝。 |
| `subdomains[]` | `ip_source` | `interface`、`http` 或 `mdns`，详见 [IP 地址来源](#ip-地址来源)。 |
| `subdomains[]` | `ip_source_param` | `http` 来源使用 URL，`mdns` 来源使用主机名；`interface` 来源不使用该字段。 |
| `subdomains[]` | `interface` | 网络接口名称；`interface` 来源必填，其余网络来源可选。 |
| `subdomains[]` | `update_interval` | 单条记录的更新间隔，单位秒；`0`（默认）表示继承域名级间隔。 |
| `subdomains[]` | `allow_ula` | 允许在 AAAA 记录中采用 IPv6 唯一本地地址（fc00::/7），默认 `false`。 |
| `subdomains[]` | `allow_local_link` | 允许在 AAAA 记录中采用 IPv6 链路本地地址（fe80::/10），默认 `false`。 |
| `subdomains[]` | `driver_params` | 驱动专有参数，仅在子域名层级有效，详见 [DRIVERS_CN.md](DRIVERS_CN.md)。 |

### 更新比对

除强制更新外，只有查到配置类型的记录，且所有地址都与本地地址一致时，才跳过更新。查询失败或没有记录时，仍会尝试更新。若 DNS 返回多个不同地址，即使目标记录已正确，也可能每个周期向服务商发起更新。

### 凭据保护

`driver_params` 通常包含 API 令牌或密钥。请勿将配置文件纳入版本控制，应限制其访问权限，并且仅为每个令牌授予完成更新所需的最小权限：

```bash
chmod 600 /etc/yaddnsc/config.json
```

作为防止意外泄露的措施，`config show` 会将 `driver_params` 中键名包含 `token`、`password`、`secret` 或 `key`（不区分大小写）的值显示为 `"***"`，并抹除解析器服务器地址与 `ip_source_param` 中 URL 内嵌的凭据（`scheme://user:pass@host` 显示为 `scheme://***@host`）；磁盘上的配置文件仍保存真实值。

## IP 地址来源

### `interface`

读取 `interface` 字段指定的本地网络接口的地址，该字段对此来源为必填。A 记录取 IPv4 地址，AAAA 记录取 IPv6 地址。除非设置 `allow_ula` 或 `allow_local_link`，IPv6 唯一本地地址与链路本地地址不参与选取。

### `http`

向 `ip_source_param` 指定的 URL 发起请求，并将响应正文按纯文本 IP 地址解析。建议使用 HTTPS 端点。URL 采用严格解析：空白与控制字符会在校验阶段被拒绝。可选的 `interface` 字段将出站请求绑定到指定接口，实际效果受系统路由与权限约束。

### `mdns`

通过组播 DNS 解析 `ip_source_param` 指定的主机名，该名称须以 `.local` 结尾；仅支持 `a` 与 `aaaa` 记录。此来源面向局域网设备，依赖组播流量，因此在容器、VPN 隧道及云网络中通常不可用。可选的 `interface` 字段指定查询所用接口，IPv6 场景下可能需要显式指定。

## DNS 解析器

未配置自定义服务器时，解析器使用单个内置服务器，默认为 `1.1.1.1:53`，可在构建时通过 `-DYADDNSC_DEFAULT_DNS_SERVER=...` 与 `-DYADDNSC_DEFAULT_DNS_PORT=...` 修改。

将 `use_custom_servers` 设为 `true` 即以配置的服务器列表取代内置服务器。此时须通过 `servers` 数组提供至少一个服务器；自定义服务器为空属于非法配置，`run`、`config test` 与 `dns resolve` 均会校验失败。`use_custom_servers` 为 `false` 时，配置的服务器列表被忽略。

服务器条目的 `address` 形式决定所用协议：

| 形式 | 协议 | 端口 |
|---|---|---|
| 纯 IPv4 或 IPv6 字面量 | UDP 上的 DNS，必要时回退 TCP | 条目 `port`（默认 53） |
| `https://host/path` | DNS-over-HTTPS | 取自 URI，默认 443 |
| `tls://host[:port]` | DNS-over-TLS | 取自 URI，默认 853 |
| `quic://host[:port]` | DNS-over-QUIC（RFC 9250；在启用 QUIC 的 OpenSSL ≥ 3.2 构建环境下自动支持） | 取自 URI，默认 853 |

采用 URI 形式时，条目中的 `port` 字段被忽略；显式写 `:0` 端口会被拒绝。IPv6 字面量可裸写（`2606:4700:4700::1111`）或加方括号（`[2606:4700:4700::1111]`）。纯形式只接受 IP 字面量——主机名、内嵌端口、路径或查询串都会被校验拒绝，因为 classic 解析器只拨号该字面量与条目中的非零 `port`。DoT 与 DoQ 地址不能包含路径、查询串或 fragment。所有形式均严格解析：地址中的空白与控制字符会在校验阶段被拒绝。

配置多个服务器时，`strategy` 决定查询顺序：

| 策略 | 行为 |
|---|---|
| `concurrent` | 并行查询各解析器，同时最多 3 个在途查询，采用最先返回的成功结果。 |
| `fallback` | 按配置顺序依次查询。 |
| `shuffle` | 每次查询随机排列顺序后依次查询。 |

一台服务器报错或没找到记录，仍会尝试其他已配置服务器；采用最先取得的可用答案。

### 主机名解析（bootstrap DNS）

yaddnsc 从不调用 `getaddrinfo`：不查询系统解析器、`/etc/hosts` 与 NSS。IP 字面量直接连接；所有主机名形式的出站端点（以主机名给出的 DoH/DoT 服务器、`http` IP 源的 URL、驱动使用的服务商 API 主机）一律通过内置 classic DNS 解析器经 bootstrap 服务器解析——优先使用配置的 `bootstrap_dns`，否则使用 `/etc/resolv.conf` 的 `nameserver` 条目。两者皆无时，主机名端点会在连接时立即失败并给出可操作的错误提示；IP 字面量端点不受影响。因此 `/etc/hosts` 中的主机名不会生效——请改为配置对应的 IP 字面量。

## TLS 与 CA 证书

服务器证书校验始终启用。CA 证书包按以下顺序确定：`SSL_CERT_FILE` 环境变量、OpenSSL 默认位置、若干平台相关的系统路径。若未找到任何证书包文件，已设置 `SSL_CERT_DIR` 时加载其中以冒号分隔的目录，否则加载 OpenSSL 默认证书目录。显式目录无效时直接失败，不会回退到其他信任源；没有可用目录时 TLS 连接失败。证书校验在任何情况下都不会关闭。如需附加证书，请将其合并为单一 PEM 证书包，并通过 `SSL_CERT_FILE` 指定：

```bash
export SSL_CERT_FILE=/etc/ssl/private/company-ca-bundle.pem
yaddnsc run
```

## 以服务方式运行

若在 CMake 配置阶段检测到 systemd 开发文件，则会安装相应的 systemd 单元；Debian 和 RPM 软件包始终包含该单元。单元在启动前校验配置，失败时自动重启，日志输出至 journal，并以动态分配的用户在受限权限下运行。

```bash
yaddnsc config test -c /etc/yaddnsc/config.json
sudo systemctl daemon-reload
sudo systemctl enable --now yaddnsc
sudo systemctl status yaddnsc
journalctl -u yaddnsc
```

单元默认读取 `/etc/yaddnsc/config.json`。如需使用其他路径，可在可选环境文件 `/etc/yaddnsc/default/yaddnsc` 中设置 `YADDNSC_CONFIG`。由于服务以动态用户运行，配置文件须对服务可读，同时仍应拒绝无关账户访问。

### Alpine 上的 OpenRC

可选的 `yaddnsc-openrc` 软件包会安装 OpenRC 服务，配置文件路径由 `/etc/conf.d/yaddnsc` 指定。

```bash
sudo rc-update add yaddnsc default
sudo rc-service yaddnsc start
sudo rc-service yaddnsc status
```

## 故障排查

| 现象 | 建议检查 |
|---|---|
| 找不到驱动 | 执行 `yaddnsc driver list`，确认 `driver_dir` 设置与模块安装情况。 |
| 配置被拒绝 | 执行 `yaddnsc config test`，查看具体校验错误。 |
| DNS 查询失败 | 执行 `yaddnsc dns resolver`，检查服务器地址、端口与防火墙规则。 |
| HTTP 来源失败 | 确认端点返回纯文本 IP 地址，且可通过 HTTPS 正常访问。 |
| TLS 校验失败 | 检查系统时间、CA 证书包与 `SSL_CERT_FILE`。 |
| mDNS 无应答 | 确认 `.local` 名称、组播可用性与所选接口。 |
| 服务启动失败 | 查看 `systemctl status yaddnsc` 与 `journalctl -u yaddnsc`。 |
| 升级后驱动被拒绝 | ABI major 不匹配时，使用目标 major 对应的 SDK 重新构建驱动；插件要求的 minor 高于宿主时，升级 yaddnsc，或改用与该宿主兼容的 SDK。 |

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

本项目依据 MIT 许可证发布，详见 [LICENSE](LICENSE)。
