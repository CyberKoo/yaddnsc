//
// net — internal socket primitives shared by the transport streams.
//

#include "socket_ops.h"

#include <cerrno>
#include <cstring>
#include <expected>
#include <optional>
#include <system_error>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>

#ifndef SO_BINDTODEVICE
#include <mutex>
#endif

#include "coro/cancel_scope.h"
#include "coro/checkpoint.hpp"
#include "coro/fd_wait.hpp"
#include "coro/scope.hpp"
#include "domain/network/address_family.h"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/address/socket_addr.h"

#include "config_cmake.h"

namespace net::detail {
namespace {

/// Per-send SIGPIPE suppression where the kernel offers it. Elsewhere the flag
/// is 0 and the socket itself was configured with SO_NOSIGPIPE at open time.
#ifdef HAVE_MSG_NOSIGNAL
constexpr int NO_SIGPIPE = MSG_NOSIGNAL;
#else
constexpr int NO_SIGPIPE = 0;
#endif

[[nodiscard]] constexpr int native_family(const domain::AddressFamily family) noexcept {
    return family == domain::AddressFamily::IPV6 ? AF_INET6 : AF_INET;
}

[[nodiscard]] constexpr bool would_block(const int errnum) noexcept {
    return errnum == EAGAIN || errnum == EWOULDBLOCK;
}

/// Create, harden and non-block-ify a socket. Returns the owning wrapper, so a
/// failure at any step leaves nothing open.
[[nodiscard]] std::expected<support::UniqueFd, IoError> open_socket(int family, int type, int protocol) noexcept {
    int raw = -1;
#ifdef SOCK_CLOEXEC
    raw = ::socket(family, type | SOCK_CLOEXEC, protocol);
    if (raw < 0 && errno == EINVAL) {
        raw = ::socket(family, type, protocol);  // kernel without SOCK_CLOEXEC
    }
#else
    raw = ::socket(family, type, protocol);
#endif
    if (raw < 0) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    support::UniqueFd fd{raw};

    const int status_flags = ::fcntl(fd.get(), F_GETFL, 0);
    if (status_flags < 0 || ::fcntl(fd.get(), F_SETFL, status_flags | O_NONBLOCK) < 0 ||
        ::fcntl(fd.get(), F_SETFD, FD_CLOEXEC) < 0) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }

#if defined(SO_NOSIGPIPE) && !defined(HAVE_MSG_NOSIGNAL)
    const int enabled = 1;
    if (::setsockopt(fd.get(), SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
#endif

    return fd;
}

}  // namespace

std::expected<support::UniqueFd, IoError> open_tcp_socket(const domain::InetAddress& target) noexcept {
    return open_socket(native_family(target.get_family()), SOCK_STREAM, IPPROTO_TCP);
}

std::expected<support::UniqueFd, IoError> open_udp_socket(const domain::AddressFamily family) noexcept {
    return open_socket(native_family(family), SOCK_DGRAM, IPPROTO_UDP);
}

std::expected<void, IoError> connect_udp_socket(const int fd, const domain::InetAddress& target,
                                                const std::uint16_t port) noexcept {
    const auto peer = SocketAddr::from_inet(target, port);
    if (!peer) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (::connect(fd, peer->raw(), peer->raw_len()) != 0 && errno != EINPROGRESS) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    return {};
}

std::expected<void, IoError> bind_to_interface([[maybe_unused]] const int fd, const std::string_view interface) {
    if (interface.empty()) {
        return {};
    }
#ifdef SO_BINDTODEVICE
    if (::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, interface.data(), static_cast<socklen_t>(interface.size())) < 0) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    return {};
#else
    // Best-effort on platforms without SO_BINDTODEVICE: the capability is
    // process-wide, so it is reported once.
    static std::once_flag warned;
    std::call_once(warned, [interface] {
        SPDLOG_WARN(R"(Interface binding for "{}" is not supported on this platform, ignoring)", interface);
    });
    return {};
#endif
}

std::expected<void, IoError> set_tcp_nodelay(const int fd) noexcept {
    const int enabled = 1;
    if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) < 0) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    return {};
}

std::expected<void, IoError> bind_local(const int fd, const domain::InetAddress& local,
                                        const std::uint16_t port) noexcept {
    const auto addr = SocketAddr::from_inet(local, port);
    if (!addr.has_value()) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    int enabled = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    if (::bind(fd, addr->raw(), addr->raw_len()) < 0) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    return {};
}

std::expected<void, IoError> set_socket_option(const int fd, const int level, const int option, const void* data,
                                               const std::size_t size) noexcept {
    if (::setsockopt(fd, level, option, data, static_cast<socklen_t>(size)) < 0) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    return {};
}

std::expected<void, std::error_code> set_socket_option_ec(const int fd, const int level, const int option,
                                                          const void* data, const std::size_t size) noexcept {
    if (::setsockopt(fd, level, option, data, static_cast<socklen_t>(size)) < 0) {
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return {};
}

std::expected<std::uint16_t, IoError> local_port(const int fd) noexcept {
    sockaddr_storage storage{};
    socklen_t length = sizeof(storage);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&storage), &length) < 0) {
        return std::unexpected(IoError::CONNECTION_FAILED);
    }
    return SocketAddr::from_raw(reinterpret_cast<const sockaddr*>(&storage), length).port();
}

coro::Task<std::expected<void, IoError>> connect_socket(const int fd, const domain::InetAddress target,
                                                        const std::uint16_t port) {
    co_await coro::checkpoint();
    const auto addr = SocketAddr::from_inet(target, port);
    if (!addr.has_value()) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }

    for (;;) {
        if (::connect(fd, addr->raw(), addr->raw_len()) == 0) {
            co_return {};
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EINPROGRESS && errno != EALREADY) {
            co_return std::unexpected(IoError::CONNECTION_FAILED);
        }
        break;  // completion is signalled by writability, then SO_ERROR
    }

    if (const std::error_code wait = co_await coro::wait_writable(fd)) {
        if (logging::level_enabled(spdlog::level::trace)) {
            SPDLOG_TRACE("Socket connect wait failed: {}", wait.message());
        }
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }

    int so_error = 0;
    socklen_t length = sizeof(so_error);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &length) < 0) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (so_error != 0) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    co_return {};
}

namespace {

template<typename T, typename TrySyscall>
[[nodiscard]] coro::Task<std::expected<T, IoError>> retry_nonblocking(const int fd, const bool wait_write,
                                                                      [[maybe_unused]] const char* syscall_name,
                                                                      TrySyscall try_syscall) {
    co_await coro::checkpoint();
    for (;;) {
        if (std::optional<T> ready = try_syscall(); ready.has_value()) {
            co_return std::move(*ready);
        }
        if (errno == EINTR) {
            continue;
        }
        if (would_block(errno)) {
            const std::error_code wait =
                wait_write ? co_await coro::wait_writable(fd) : co_await coro::wait_readable(fd);
            if (wait) {
                if (logging::level_enabled(spdlog::level::trace)) {
                    SPDLOG_TRACE("Socket {} wait failed: {}", wait_write ? "write" : "read", wait.message());
                }
                co_return std::unexpected(IoError::CONNECTION_FAILED);
            }
            continue;
        }
        if (logging::level_enabled(spdlog::level::trace)) {
            SPDLOG_TRACE("Socket {} failed: {}", syscall_name, std::strerror(errno));
        }
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
}

}  // namespace

coro::Task<std::expected<std::size_t, IoError>> recv_some(const int fd, const std::span<std::uint8_t> buf) {
    co_return co_await retry_nonblocking<std::size_t>(fd, false, "recv", [fd, buf]() -> std::optional<std::size_t> {
        const ssize_t received = ::recv(fd, buf.data(), buf.size(), 0);
        return received >= 0 ? std::optional<std::size_t>{static_cast<std::size_t>(received)} : std::nullopt;
    });
}

coro::Task<std::expected<std::size_t, IoError>> send_some(const int fd, const std::span<const std::uint8_t> data) {
    co_return co_await retry_nonblocking<std::size_t>(fd, true, "send", [fd, data]() -> std::optional<std::size_t> {
        const ssize_t sent = ::send(fd, data.data(), data.size(), NO_SIGPIPE);
        return sent >= 0 ? std::optional<std::size_t>{static_cast<std::size_t>(sent)} : std::nullopt;
    });
}

coro::Task<std::expected<void, IoError>> recv_exact(const int fd, const std::span<std::uint8_t> buf) {
    (co_await coro::current_scope()).throw_if_cancelled();
    auto remaining = buf;
    while (!remaining.empty()) {
        auto received = co_await recv_some(fd, remaining);
        if (!received) {
            co_return std::unexpected(received.error());
        }
        if (*received == 0) {
            co_return std::unexpected(IoError::END_OF_STREAM);  // EOF mid-message
        }
        remaining = remaining.subspan(*received);
    }
    co_return {};
}

coro::Task<std::expected<void, IoError>> send_all(const int fd, const std::span<const std::uint8_t> data) {
    (co_await coro::current_scope()).throw_if_cancelled();
    auto remaining = data;
    while (!remaining.empty()) {
        auto sent = co_await send_some(fd, remaining);
        if (!sent) {
            co_return std::unexpected(sent.error());
        }
        remaining = remaining.subspan(*sent);
    }
    co_return {};
}

coro::Task<std::expected<Datagram, IoError>> recv_datagram(const int fd, const std::span<std::uint8_t> buf) {
    co_return co_await retry_nonblocking<Datagram>(fd, false, "recvmsg", [fd, buf]() -> std::optional<Datagram> {
        sockaddr_storage storage{};
        iovec buffer{buf.data(), buf.size()};
        msghdr message{};
        message.msg_name = &storage;
        message.msg_namelen = sizeof(storage);
        message.msg_iov = &buffer;
        message.msg_iovlen = 1;
        const ssize_t received = ::recvmsg(fd, &message, 0);
        if (received < 0) {
            return std::nullopt;
        }
        const SocketAddr peer = SocketAddr::from_raw(reinterpret_cast<const sockaddr*>(&storage), message.msg_namelen);
        const std::optional<domain::InetAddress> from = peer.address();
        return Datagram{static_cast<std::size_t>(received), from.value_or(domain::InetAddress{}), peer.port(),
                        (message.msg_flags & MSG_TRUNC) != 0};
    });
}

coro::Task<std::expected<void, IoError>> send_datagram(const int fd, const domain::InetAddress target,
                                                       const std::uint16_t port,
                                                       const std::span<const std::uint8_t> data) {
    const auto addr = SocketAddr::from_inet(target, port);
    if (!addr.has_value()) {
        co_await coro::checkpoint();
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    auto sent = co_await retry_nonblocking<int>(fd, true, "sendto", [fd, data, &addr]() -> std::optional<int> {
        const ssize_t n = ::sendto(fd, data.data(), data.size(), NO_SIGPIPE, addr->raw(), addr->raw_len());
        return n >= 0 ? std::optional<int>{0} : std::nullopt;
    });
    if (!sent) {
        co_return std::unexpected(sent.error());
    }
    co_return {};
}

}  // namespace net::detail
