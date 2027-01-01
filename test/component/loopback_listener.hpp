//
// Portable POSIX loopback TCP and UDP listeners for component tests (Linux + macOS).
//
// Reuses net::detail::open_{tcp,udp}_socket / bind_local / local_port so
// FD_CLOEXEC, O_NONBLOCK, SO_REUSEADDR, and SO_NOSIGPIPE stay in one place
// without duplicating raw ::socket / Linux-only flags across test files.
//

#ifndef YADDNSC_TEST_COMPONENT_LOOPBACK_LISTENER_HPP
#define YADDNSC_TEST_COMPONENT_LOOPBACK_LISTENER_HPP

#include <cstdint>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>

#include "domain/network/address_family.h"
#include "domain/network/inet_address.h"
#include "infrastructure/network/transport/socket_ops.h"
#include "support/platform/fd.hpp"

namespace test_net {

namespace detail {

[[nodiscard]] inline domain::InetAddress loopback_address(const domain::AddressFamily family) noexcept {
    const auto parsed = domain::InetAddress::parse(family == domain::AddressFamily::IPV6 ? "::1" : "127.0.0.1");
    return parsed.value_or(domain::InetAddress{});
}

}  // namespace detail

/// Portable non-blocking IPv4/IPv6 loopback TCP listener bound to an ephemeral port.
class LoopbackTcpListener final {
public:
    LoopbackTcpListener() = default;

    [[nodiscard]] bool open(const domain::AddressFamily family = domain::AddressFamily::IPV4,
                            const int backlog = 16) noexcept {
        const domain::InetAddress loopback = detail::loopback_address(family);
        auto opened = net::detail::open_tcp_socket(loopback);
        if (!opened) {
            return false;
        }
        if (!net::detail::bind_local(opened->get(), loopback, 0)) {
            return false;
        }
        const auto bound_port = net::detail::local_port(opened->get());
        if (!bound_port) {
            return false;
        }
        if (::listen(opened->get(), backlog) != 0) {
            return false;
        }

        fd_ = std::move(*opened);
        port_ = *bound_port;
        return true;
    }

    void close() noexcept {
        fd_.reset();
        port_ = 0;
    }

    [[nodiscard]] int fd() const noexcept { return fd_.get(); }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    /// Wait up to `timeout_ms` for an incoming connection and return an owning
    /// RAII descriptor with FD_CLOEXEC, SO_NOSIGPIPE (on macOS/BSD), and an
    /// explicit blocking/non-blocking mode applied.
    ///
    /// Note: on Linux `::accept()` clears `O_NONBLOCK` on the accepted socket,
    /// whereas on macOS/BSD `::accept()` inherits `O_NONBLOCK` from the
    /// listening socket. Normalizing `O_NONBLOCK` here keeps Linux and macOS
    /// behavior identical.
    [[nodiscard]] support::UniqueFd poll_accept(const int timeout_ms, const bool nonblocking = false) noexcept {
        if (!fd_) {
            return {};
        }
        pollfd pfd{.fd = fd_.get(), .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, timeout_ms) <= 0) {
            return {};
        }
        support::UniqueFd client{::accept(fd_.get(), nullptr, nullptr)};
        if (!client) {
            return {};
        }
        ::fcntl(client.get(), F_SETFD, FD_CLOEXEC);
        const int flags = ::fcntl(client.get(), F_GETFL, 0);
        if (flags < 0) {
            return {};
        }
        const int target_flags = nonblocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
        if (target_flags != flags && ::fcntl(client.get(), F_SETFL, target_flags) != 0) {
            return {};
        }
#ifdef SO_NOSIGPIPE
        int no_sigpipe = 1;
        ::setsockopt(client.get(), SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif
        return client;
    }

private:
    support::UniqueFd fd_{};
    std::uint16_t port_{0};
};

/// Portable non-blocking IPv4/IPv6 loopback UDP socket bound to an ephemeral port
/// (for datagram DNS, QUIC/DoQ, and similar UDP component servers).
class LoopbackUdpListener final {
public:
    LoopbackUdpListener() = default;

    [[nodiscard]] bool open(const domain::AddressFamily family = domain::AddressFamily::IPV4) noexcept {
        const domain::InetAddress loopback = detail::loopback_address(family);
        auto opened = net::detail::open_udp_socket(family);
        if (!opened) {
            return false;
        }
        if (!net::detail::bind_local(opened->get(), loopback, 0)) {
            return false;
        }
        const auto bound_port = net::detail::local_port(opened->get());
        if (!bound_port) {
            return false;
        }

        fd_ = std::move(*opened);
        port_ = *bound_port;
        return true;
    }

    void close() noexcept {
        fd_.reset();
        port_ = 0;
    }

    [[nodiscard]] int fd() const noexcept { return fd_.get(); }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    /// Wait up to `timeout_ms` for a datagram to become readable.
    [[nodiscard]] bool poll_readable(const int timeout_ms) noexcept {
        if (!fd_) {
            return false;
        }
        pollfd pfd{.fd = fd_.get(), .events = POLLIN, .revents = 0};
        return ::poll(&pfd, 1, timeout_ms) > 0;
    }

private:
    support::UniqueFd fd_{};
    std::uint16_t port_{0};
};

}  // namespace test_net

#endif  // YADDNSC_TEST_COMPONENT_LOOPBACK_LISTENER_HPP
