//
// net — TlsStream implementation.
//

#include "stream.h"

#include <cassert>
#include <csignal>
#include <expected>
#include <limits>
#include <span>
#include <string>
#include <system_error>
#include <utility>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <spdlog/spdlog.h>

#include "coro/cancelled.h"
#include "coro/checkpoint.hpp"
#include "coro/fd_wait.hpp"
#include "infrastructure/logging/level_enabled.h"
#include "infrastructure/network/tls/context.h"
#include "infrastructure/network/tls/detail/openssl_access.hpp"
#include "infrastructure/network/tls/detail/ssl_util.h"
#include "infrastructure/network/tls/openssl_error.hpp"
#include "infrastructure/network/tls/session_config.h"

namespace net {
namespace {

/// OpenSSL wants an int length; clamp rather than narrow silently.
[[nodiscard]] int openssl_length(const std::size_t size) noexcept {
    constexpr auto LIMIT = static_cast<std::size_t>(std::numeric_limits<int>::max());
    return size > LIMIT ? std::numeric_limits<int>::max() : static_cast<int>(size);
}

[[nodiscard]] coro::Task<std::error_code> direction_wait(const int fd, const detail::SslWaitAction action) {
    if (action == detail::SslWaitAction::WAIT_WRITE) {
        co_return co_await coro::wait_writable(fd);
    }
    co_return co_await coro::wait_readable(fd);
}

/// Suppress SIGPIPE on the calling thread for the duration of a single
/// non-blocking OpenSSL call.
template<typename Fn>
[[nodiscard]] int without_sigpipe(Fn&& fn) noexcept {
    sigset_t pipe_mask{};
    sigemptyset(&pipe_mask);
    sigaddset(&pipe_mask, SIGPIPE);

    sigset_t pending_before{};
    sigpending(&pending_before);
    const bool already_pending = sigismember(&pending_before, SIGPIPE) == 1;

    sigset_t saved_mask{};
    const bool masked = pthread_sigmask(SIG_BLOCK, &pipe_mask, &saved_mask) == 0;

    const int result = fn();

    if (masked) {
        if (!already_pending) {
            sigset_t pending_after{};
            sigpending(&pending_after);
            if (sigismember(&pending_after, SIGPIPE) == 1) {
#if defined(__linux__)
                constexpr timespec ZERO{0, 0};
                while (sigtimedwait(&pipe_mask, nullptr, &ZERO) < 0 && errno == EINTR) {
                }
#else
                int sig = 0;
                sigwait(&pipe_mask, &sig);
#endif
            }
        }
        pthread_sigmask(SIG_SETMASK, &saved_mask, nullptr);
    }
    return result;
}

}  // namespace

TlsStream::TlsStream(domain::InetAddress address, const std::uint16_t port, std::shared_ptr<const TlsContext> context,
                     ConnectOptions options, TlsOptions tls_options)
    : tcp_(address, port, std::move(options)), tls_options_(std::move(tls_options)), context_(std::move(context)) {}

TlsStream::~TlsStream() noexcept {
    close();
}

std::string TlsStream::peer_label() const {
    return detail::format_peer_label(tls_options_, tcp_.address(), tcp_.port());
}

coro::Task<std::expected<void, IoError>> TlsStream::ensure_connected() {
    co_await coro::checkpoint();
    if (connected()) {
        co_return {};
    }
    close();
    if (auto tcp_ready = co_await tcp_.ensure_connected(); !tcp_ready) {
        co_return tcp_ready;
    }
    if (auto prepared = prepare_session(); !prepared) {
        close();
        co_return prepared;
    }
    try {
        if (auto handshaken = co_await handshake(); !handshaken) {
            close();
            co_return handshaken;
        }
    } catch (const coro::Cancelled&) {
        close();
        throw;
    }
    const unsigned char* alpn_data = nullptr;
    unsigned int alpn_len = 0;
    SSL_get0_alpn_selected(ssl_.get(), &alpn_data, &alpn_len);
    if (alpn_data != nullptr && alpn_len > 0) {
        negotiated_alpn_.assign(reinterpret_cast<const char*>(alpn_data), alpn_len);
    } else {
        negotiated_alpn_.clear();
    }
    state_ = ConnectionState::ESTABLISHED;
    if (logging::level_enabled(spdlog::level::debug)) {
        SPDLOG_DEBUG("TLS session established with {} via {} using {} {}, ALPN {}", peer_label(),
                     tcp_.address().to_string(), SSL_get_version(ssl_.get()), SSL_get_cipher(ssl_.get()),
                     negotiated_alpn_.empty() ? "none" : negotiated_alpn_);
    }
    co_return {};
}

std::expected<void, IoError> TlsStream::prepare_session() {
    if (context_ == nullptr) {
        SPDLOG_DEBUG("TLS stream has no trust context; build one off-loop with TlsContext::create");
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }

    detail::SslPtr ssl = detail::TlsOpenSslAccess::create_ssl(*context_);
    if (!ssl) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_new failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }
    if (SSL_set_fd(ssl.get(), tcp_.native_handle()) != 1) {
        if (logging::level_enabled(spdlog::level::debug)) {
            SPDLOG_DEBUG("SSL_set_fd failed: {}", detail::ssl_errors());
        } else {
            ERR_clear_error();
        }
        return std::unexpected(IoError::TLS_HANDSHAKE_FAILED);
    }
    if (auto identified = detail::apply_verification_identity(
            ssl.get(), SSL_get0_param(ssl.get()), detail::verification_identity(tls_options_, tcp_.address()));
        !identified) {
        return identified;
    }
    if (auto offered = detail::apply_alpn(ssl.get(), tls_options_.alpn_proto); !offered) {
        return offered;
    }
    SSL_set_mode(ssl.get(), SSL_MODE_ENABLE_PARTIAL_WRITE);

    ssl_ = std::move(ssl);
    state_ = ConnectionState::HANDSHAKING;
    return {};
}

template<typename SslCall>
coro::Task<std::expected<int, IoError>> TlsStream::drive_ssl(SslCall ssl_call, const bool eof_is_end_of_stream,
                                                             const IoError failure_error,
                                                             [[maybe_unused]] const char* op_name) {
    for (;;) {
        ERR_clear_error();
        const int result = without_sigpipe(ssl_call);
        if (result > 0) {
            co_return result;
        }
        const auto action = detail::classify_ssl_error(SSL_get_error(ssl_.get(), result));
        switch (action) {
            case detail::SslWaitAction::WAIT_READ:
            case detail::SslWaitAction::WAIT_WRITE:
                if (const std::error_code wait = co_await direction_wait(tcp_.native_handle(), action)) {
                    state_ = ConnectionState::FAILED;
                    if (logging::level_enabled(spdlog::level::trace)) {
                        SPDLOG_TRACE("TLS {} wait failed: {}", op_name, wait.message());
                    }
                    co_return std::unexpected(IoError::CONNECTION_FAILED);
                }
                break;
            case detail::SslWaitAction::END_OF_STREAM:
                state_ = ConnectionState::FAILED;
                if (eof_is_end_of_stream) {
                    co_return std::unexpected(IoError::END_OF_STREAM);
                }
                [[fallthrough]];
            case detail::SslWaitAction::FAILED:
                state_ = ConnectionState::FAILED;
                if (failure_error == IoError::TLS_HANDSHAKE_FAILED) {
                    if (logging::level_enabled(spdlog::level::debug)) {
                        SPDLOG_DEBUG("TLS handshake failed for {}: {}", peer_label(), detail::ssl_errors());
                    } else {
                        ERR_clear_error();
                    }
                } else {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
                    if (logging::level_enabled(spdlog::level::trace)) {
                        SPDLOG_TRACE("TLS {} failed: {}", op_name, detail::ssl_errors());
                    } else {
                        ERR_clear_error();
                    }
#else
                    ERR_clear_error();
#endif
                }
                co_return std::unexpected(failure_error);
        }
    }
}

coro::Task<std::expected<void, IoError>> TlsStream::handshake() {
    co_await coro::checkpoint();
    auto done = co_await drive_ssl([this] { return SSL_connect(ssl_.get()); }, false, IoError::TLS_HANDSHAKE_FAILED,
                                   "handshake");
    if (!done) {
        co_return std::unexpected(done.error());
    }
    co_return {};
}

coro::Task<std::expected<std::size_t, IoError>> TlsStream::read_some(std::span<std::uint8_t> buf) {
    co_await coro::checkpoint();
    if (buf.empty()) {
        co_return 0;
    }
    if (state_ != ConnectionState::ESTABLISHED) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    assert(ssl_ != nullptr);
    auto received = co_await drive_ssl([&] { return SSL_read(ssl_.get(), buf.data(), openssl_length(buf.size())); },
                                       true, IoError::CONNECTION_FAILED, "read");
    if (!received) {
        co_return std::unexpected(received.error());
    }
    co_return static_cast<std::size_t>(*received);
}

coro::Task<std::expected<void, IoError>> TlsStream::read_exact(std::span<std::uint8_t> buf) {
    co_await coro::checkpoint();
    auto remaining = buf;
    while (!remaining.empty()) {
        auto received = co_await read_some(remaining);
        if (!received) {
            co_return std::unexpected(received.error());
        }
        assert(*received > 0);
        remaining = remaining.subspan(*received);
    }
    co_return {};
}

coro::Task<std::expected<void, IoError>> TlsStream::send_all(std::span<const std::uint8_t> data) {
    co_await coro::checkpoint();
    if (data.empty()) {
        co_return {};
    }
    if (state_ != ConnectionState::ESTABLISHED) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    assert(ssl_ != nullptr);
    auto remaining = data;
    while (!remaining.empty()) {
        auto sent = co_await drive_ssl(
            [&] { return SSL_write(ssl_.get(), remaining.data(), openssl_length(remaining.size())); }, false,
            IoError::CONNECTION_FAILED, "write");
        if (!sent) {
            co_return std::unexpected(sent.error());
        }
        remaining = remaining.subspan(static_cast<std::size_t>(*sent));
    }
    co_return {};
}

void TlsStream::close() noexcept {
    state_ = ConnectionState::CLOSED;
    negotiated_alpn_.clear();
    // SSL_free before the socket it borrows is closed.
    ssl_.reset();
    tcp_.close();
}

bool TlsStream::connected() const noexcept {
    assert(state_ != ConnectionState::ESTABLISHED || ssl_ != nullptr);
    return state_ == ConnectionState::ESTABLISHED && tcp_.connected();
}

std::string_view TlsStream::negotiated_alpn() const noexcept {
    return negotiated_alpn_;
}

StepStream* TlsStream::as_step_stream() noexcept {
    return &step_adapter_;
}

StepResult TlsStream::step_read(std::span<std::uint8_t> buf) noexcept {
    if (state_ != ConnectionState::ESTABLISHED || ssl_ == nullptr) {
        return {.status = StepStatus::CONNECTION_FAILED, .bytes = 0};
    }
    if (buf.empty()) {
        return {.status = StepStatus::OK, .bytes = 0};
    }
    ERR_clear_error();
    const int result = without_sigpipe([&] { return SSL_read(ssl_.get(), buf.data(), openssl_length(buf.size())); });
    if (result > 0) {
        return {.status = StepStatus::OK, .bytes = static_cast<std::size_t>(result)};
    }
    const auto action = detail::classify_ssl_error(SSL_get_error(ssl_.get(), result));
    switch (action) {
        case detail::SslWaitAction::WAIT_READ:
            return {.status = StepStatus::WANT_READ, .bytes = 0};
        case detail::SslWaitAction::WAIT_WRITE:
            return {.status = StepStatus::WANT_WRITE, .bytes = 0};
        case detail::SslWaitAction::END_OF_STREAM:
            state_ = ConnectionState::FAILED;
            return {.status = StepStatus::END_OF_STREAM, .bytes = 0};
        case detail::SslWaitAction::FAILED:
            state_ = ConnectionState::FAILED;
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
            try {
                if (logging::level_enabled(spdlog::level::trace)) {
                    SPDLOG_TRACE("TLS step read failed: {}", detail::ssl_errors());
                } else {
                    ERR_clear_error();
                }
            } catch (...) {
                ERR_clear_error();
            }
#else
            ERR_clear_error();
#endif
            return {.status = StepStatus::CONNECTION_FAILED, .bytes = 0};
    }
    state_ = ConnectionState::FAILED;
    return {.status = StepStatus::CONNECTION_FAILED, .bytes = 0};
}

StepResult TlsStream::step_write(std::span<const std::uint8_t> data) noexcept {
    if (state_ != ConnectionState::ESTABLISHED || ssl_ == nullptr) {
        return {.status = StepStatus::CONNECTION_FAILED, .bytes = 0};
    }
    if (data.empty()) {
        return {.status = StepStatus::OK, .bytes = 0};
    }
    ERR_clear_error();
    const int result = without_sigpipe([&] { return SSL_write(ssl_.get(), data.data(), openssl_length(data.size())); });
    if (result > 0) {
        return {.status = StepStatus::OK, .bytes = static_cast<std::size_t>(result)};
    }
    const auto action = detail::classify_ssl_error(SSL_get_error(ssl_.get(), result));
    switch (action) {
        case detail::SslWaitAction::WAIT_READ:
            return {.status = StepStatus::WANT_READ, .bytes = 0};
        case detail::SslWaitAction::WAIT_WRITE:
            return {.status = StepStatus::WANT_WRITE, .bytes = 0};
        case detail::SslWaitAction::END_OF_STREAM:
        case detail::SslWaitAction::FAILED:
            state_ = ConnectionState::FAILED;
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
            try {
                if (logging::level_enabled(spdlog::level::trace)) {
                    SPDLOG_TRACE("TLS step write failed: {}", detail::ssl_errors());
                } else {
                    ERR_clear_error();
                }
            } catch (...) {
                ERR_clear_error();
            }
#else
            ERR_clear_error();
#endif
            return {.status = StepStatus::CONNECTION_FAILED, .bytes = 0};
    }
    state_ = ConnectionState::FAILED;
    return {.status = StepStatus::CONNECTION_FAILED, .bytes = 0};
}

coro::Task<std::expected<void, IoError>> TlsStream::step_wait_ready(const bool want_read, const bool want_write) {
    co_await coro::checkpoint();
    if (state_ != ConnectionState::ESTABLISHED || !tcp_.connected()) {
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    if (!want_read && !want_write) {
        co_return {};
    }
    const int fd = tcp_.native_handle();
    std::error_code wait;
    if (want_read && want_write) {
        wait = co_await coro::wait_read_or_write(fd);
    } else if (want_read) {
        wait = co_await coro::wait_readable(fd);
    } else {
        wait = co_await coro::wait_writable(fd);
    }
    if (wait) {
        state_ = ConnectionState::FAILED;
        if (logging::level_enabled(spdlog::level::trace)) {
            SPDLOG_TRACE("TLS step wait failed: {}", wait.message());
        }
        co_return std::unexpected(IoError::CONNECTION_FAILED);
    }
    co_return {};
}

}  // namespace net
