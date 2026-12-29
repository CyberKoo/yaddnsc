//
// Unit tests for quic::detail::ssl_error_log helpers and
// quic::detail::QuicTransportHandle / prepare_quic_transport().
//

#include "config_cmake.h"

#if YADDNSC_HAS_QUIC

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include "domain/network/inet_address.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/quic/detail/ssl_error_log.h"
#include "infrastructure/network/quic/detail/ssl_setup.h"
#include "infrastructure/network/tls/context.h"
#include "infrastructure/network/transport/io_error.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_options.h"
#include "infrastructure/network/transport/quic_stream.h"

namespace {

using net::ConnectOptions;
using net::IoError;
using net::QuicContext;
using net::QuicOptions;
using net::QuicStreamError;
using net::TlsContext;
using net::TlsOptions;
using net::TlsTrustOptions;
using net::quic::detail::clear_or_debug_handshake_error;
using net::quic::detail::clear_or_debug_ssl_error;
using net::quic::detail::clear_or_trace_ssl_error;
using net::quic::detail::clear_or_trace_stream_error;
using net::quic::detail::prepare_quic_transport;
using net::quic::detail::QuicTransportHandle;

[[nodiscard]] std::shared_ptr<spdlog::logger> current_default_logger() {
    if (spdlog::default_logger_raw() == nullptr) {
        return nullptr;
    }
    return spdlog::default_logger();
}

class ScopedDefaultLogger {
public:
    explicit ScopedDefaultLogger(const spdlog::level::level_enum level)
        : original_(current_default_logger()), sink_(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(16)) {
        logger_ = std::make_shared<spdlog::logger>("yaddnsc_quic_ssl_detail_test", sink_);
        logger_->set_level(level);
        spdlog::set_default_logger(logger_);
    }

    ~ScopedDefaultLogger() { spdlog::set_default_logger(original_); }

    ScopedDefaultLogger(const ScopedDefaultLogger&) = delete;
    ScopedDefaultLogger& operator=(const ScopedDefaultLogger&) = delete;

    [[nodiscard]] std::vector<std::string> messages() const { return sink_->last_formatted(); }

    void set_level(const spdlog::level::level_enum level) { logger_->set_level(level); }

private:
    std::shared_ptr<spdlog::logger> original_;
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> sink_;
    std::shared_ptr<spdlog::logger> logger_;
};

void push_synthetic_ssl_error() {
    ERR_clear_error();
    ERR_raise(ERR_LIB_USER, ERR_R_INTERNAL_ERROR);
    ASSERT_NE(ERR_peek_error(), 0UL);
}

[[nodiscard]] std::shared_ptr<const QuicContext> make_test_quic_context() {
    auto tls_ctx = TlsContext::create(TlsTrustOptions{.verify_peer = false});
    EXPECT_TRUE(tls_ctx.has_value());
    if (!tls_ctx) {
        return nullptr;
    }
    auto quic_ctx = QuicContext::create_from(**tls_ctx);
    EXPECT_TRUE(quic_ctx.has_value());
    if (!quic_ctx) {
        return nullptr;
    }
    return std::move(*quic_ctx);
}

TEST(QuicSslErrorLogTest, ClearOrDebugHelpers_AlwaysDrainQueueAndRespectRuntimeLevel) {
    ScopedDefaultLogger log_env(spdlog::level::info);

    push_synthetic_ssl_error();
    clear_or_debug_ssl_error("QUIC SSL_new");
    EXPECT_EQ(ERR_peek_error(), 0UL);

    push_synthetic_ssl_error();
    clear_or_debug_handshake_error("example.com:443");
    EXPECT_EQ(ERR_peek_error(), 0UL);
    EXPECT_TRUE(log_env.messages().empty());

    log_env.set_level(spdlog::level::debug);

    push_synthetic_ssl_error();
    clear_or_debug_ssl_error("QUIC SSL_new");
    EXPECT_EQ(ERR_peek_error(), 0UL);

    push_synthetic_ssl_error();
    clear_or_debug_handshake_error("example.com:443");
    EXPECT_EQ(ERR_peek_error(), 0UL);

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
    const auto msgs = log_env.messages();
    ASSERT_EQ(msgs.size(), 2U);
    EXPECT_NE(msgs[0].find("QUIC SSL_new"), std::string::npos);
    EXPECT_NE(msgs[1].find("example.com:443"), std::string::npos);
#endif
}

TEST(QuicSslErrorLogTest, ClearOrTraceHelpers_AlwaysDrainQueueAndFormatStreamErrors) {
    ScopedDefaultLogger log_env(spdlog::level::debug);

    push_synthetic_ssl_error();
    clear_or_trace_ssl_error("QUIC SSL_new_stream");
    EXPECT_EQ(ERR_peek_error(), 0UL);

    push_synthetic_ssl_error();
    clear_or_trace_stream_error(4U, "read", QuicStreamError::connection_failed(std::nullopt, 4U));
    EXPECT_EQ(ERR_peek_error(), 0UL);
    EXPECT_TRUE(log_env.messages().empty());

    log_env.set_level(spdlog::level::trace);

    push_synthetic_ssl_error();
    clear_or_trace_ssl_error("QUIC SSL_new_stream");
    EXPECT_EQ(ERR_peek_error(), 0UL);

    push_synthetic_ssl_error();
    clear_or_trace_stream_error(4U, "read", QuicStreamError::stream_reset(0x1a2bU, 4U));
    EXPECT_EQ(ERR_peek_error(), 0UL);

    push_synthetic_ssl_error();
    clear_or_trace_stream_error(8U, "write", QuicStreamError::connection_failed(std::nullopt, 8U));
    EXPECT_EQ(ERR_peek_error(), 0UL);

#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_TRACE
    const auto msgs = log_env.messages();
    ASSERT_EQ(msgs.size(), 3U);
    EXPECT_NE(msgs[0].find("QUIC SSL_new_stream"), std::string::npos);
    EXPECT_NE(msgs[1].find("aborted by peer"), std::string::npos);
    EXPECT_NE(msgs[1].find("0x1a2b"), std::string::npos);
    EXPECT_NE(msgs[2].find("CONNECTION_FAILED"), std::string::npos);
#endif
}

TEST(QuicSslSetupTest, QuicTransportHandle_DefaultEmptyAndReset_AreSafe) {
    QuicTransportHandle handle;
    EXPECT_FALSE(static_cast<bool>(handle));
    EXPECT_EQ(handle.fd(), -1);
    EXPECT_EQ(handle.ssl(), nullptr);

    handle.reset();
    EXPECT_FALSE(static_cast<bool>(handle));
    EXPECT_EQ(handle.fd(), -1);
    EXPECT_EQ(handle.ssl(), nullptr);
}

TEST(QuicSslSetupTest, PrepareQuicTransport_NullContext_ReturnsTlsHandshakeFailed) {
    const auto loopback = domain::InetAddress::parse("127.0.0.1");
    ASSERT_TRUE(loopback.has_value());

    const auto prepared =
        prepare_quic_transport(*loopback, 4433U, /*context=*/nullptr, ConnectOptions{}, TlsOptions{}, QuicOptions{});
    ASSERT_FALSE(prepared.has_value());
    EXPECT_EQ(prepared.error(), IoError::TLS_HANDSHAKE_FAILED);
}

TEST(QuicSslSetupTest, PrepareQuicTransport_OversizedSniHostname_ReturnsTlsHandshakeFailed) {
    const auto loopback = domain::InetAddress::parse("127.0.0.1");
    ASSERT_TRUE(loopback.has_value());
    const auto quic_ctx = make_test_quic_context();
    ASSERT_NE(quic_ctx, nullptr);

    const TlsOptions tls_options{.sni_hostname = std::string(300U, 'a')};
    const auto prepared =
        prepare_quic_transport(*loopback, 4433U, quic_ctx.get(), ConnectOptions{}, tls_options, QuicOptions{});
    ASSERT_FALSE(prepared.has_value());
    EXPECT_EQ(prepared.error(), IoError::TLS_HANDSHAKE_FAILED);
    EXPECT_EQ(ERR_peek_error(), 0UL);
}

TEST(QuicSslSetupTest, PrepareQuicTransport_ValidLoopback_ConfiguresHandleAndSupportsMoveAndReset) {
    const auto loopback = domain::InetAddress::parse("127.0.0.1");
    ASSERT_TRUE(loopback.has_value());
    const auto quic_ctx = make_test_quic_context();
    ASSERT_NE(quic_ctx, nullptr);

    const TlsOptions tls_options{.sni_hostname = "localhost", .alpn_proto = {3U, 'd', 'o', 'q'}};
    auto first = prepare_quic_transport(*loopback, 4433U, quic_ctx.get(), ConnectOptions{}, tls_options, QuicOptions{});
    ASSERT_TRUE(first.has_value());
    EXPECT_TRUE(static_cast<bool>(*first));
    EXPECT_GE(first->fd(), 0);
    ASSERT_NE(first->ssl(), nullptr);
    EXPECT_EQ(SSL_get_blocking_mode(first->ssl()), 0);

    const int first_fd = first->fd();
    ssl_st* const first_ssl = first->ssl();

    QuicTransportHandle moved{std::move(*first)};
    EXPECT_FALSE(static_cast<bool>(*first));  // NOLINT(bugprone-use-after-move) -- verify moved-from emptiness
    EXPECT_EQ(first->fd(), -1);               // NOLINT(bugprone-use-after-move) -- verify moved-from emptiness
    EXPECT_EQ(first->ssl(), nullptr);         // NOLINT(bugprone-use-after-move) -- verify moved-from emptiness
    EXPECT_TRUE(static_cast<bool>(moved));
    EXPECT_EQ(moved.fd(), first_fd);
    EXPECT_EQ(moved.ssl(), first_ssl);

    auto second =
        prepare_quic_transport(*loopback, 4433U, quic_ctx.get(), ConnectOptions{}, tls_options, QuicOptions{});
    ASSERT_TRUE(second.has_value());
    const int second_fd = second->fd();
    ssl_st* const second_ssl = second->ssl();

    moved = std::move(*second);
    EXPECT_FALSE(static_cast<bool>(*second));  // NOLINT(bugprone-use-after-move) -- verify moved-from emptiness
    EXPECT_EQ(second->fd(), -1);               // NOLINT(bugprone-use-after-move) -- verify moved-from emptiness
    EXPECT_EQ(second->ssl(), nullptr);         // NOLINT(bugprone-use-after-move) -- verify moved-from emptiness
    EXPECT_TRUE(static_cast<bool>(moved));
    EXPECT_EQ(moved.fd(), second_fd);
    EXPECT_EQ(moved.ssl(), second_ssl);

    moved.reset();
    moved.reset();
    EXPECT_FALSE(static_cast<bool>(moved));
    EXPECT_EQ(moved.fd(), -1);
    EXPECT_EQ(moved.ssl(), nullptr);
}

}  // namespace

#endif  // YADDNSC_HAS_QUIC
