//
// Component test for DNS over QUIC (RFC 9250) over real loopback UDP using
// OpenSSL 3.5's QUIC server API (OSSL_QUIC_server_method).
//

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <unistd.h>

#include "coro/loop.h"
#include "coro/run.hpp"
#include "coro/scope.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error.h"
#include "domain/network/address_family.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/codec/framing.hpp"
#include "infrastructure/dns/codec/parser.h"
#include "infrastructure/dns/endpoint/policy.h"
#include "infrastructure/dns/resolver/doq.h"
#include "infrastructure/network/factory/default_quic_factory.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/tls/context.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "infrastructure/network/transport/quic_options.h"
#include "infrastructure/network/transport/socket_ops.h"
#include "support/bytes.hpp"
#include "support/platform/fd.hpp"

namespace {

struct SslCtxDeleter {
    void operator()(SSL_CTX* ctx) const noexcept { SSL_CTX_free(ctx); }
};

struct SslDeleter {
    void operator()(SSL* ssl) const noexcept { SSL_free(ssl); }
};

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* key) const noexcept { EVP_PKEY_free(key); }
};

struct X509Deleter {
    void operator()(X509* cert) const noexcept { X509_free(cert); }
};

struct FileDeleter {
    void operator()(std::FILE* file) const noexcept {
        if (file != nullptr) {
            std::fclose(file);
        }
    }
};

using SslCtxPtr = std::unique_ptr<SSL_CTX, SslCtxDeleter>;
using SslPtr = std::unique_ptr<SSL, SslDeleter>;
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using X509Ptr = std::unique_ptr<X509, X509Deleter>;
using FilePtr = std::unique_ptr<std::FILE, FileDeleter>;

struct EphemeralCert {
    EvpPkeyPtr key;
    X509Ptr cert;
    std::filesystem::path pem_path;

    EphemeralCert() = default;
    EphemeralCert(const EphemeralCert&) = delete;
    EphemeralCert& operator=(const EphemeralCert&) = delete;
    EphemeralCert(EphemeralCert&&) noexcept = default;
    EphemeralCert& operator=(EphemeralCert&&) noexcept = default;

    ~EphemeralCert() noexcept {
        if (!pem_path.empty()) {
            std::error_code ec;
            std::filesystem::remove(pem_path, ec);
        }
    }
};

[[nodiscard]] EphemeralCert generate_self_signed_cert() {
    EphemeralCert out;
    out.key.reset(EVP_EC_gen("P-256"));
    EXPECT_NE(out.key, nullptr);

    out.cert.reset(X509_new());
    EXPECT_NE(out.cert, nullptr);
    EXPECT_EQ(X509_set_version(out.cert.get(), 2), 1);  // X.509 v3
    EXPECT_EQ(ASN1_INTEGER_set(X509_get_serialNumber(out.cert.get()), 1), 1);
    EXPECT_NE(X509_gmtime_adj(X509_getm_notBefore(out.cert.get()), -60), nullptr);
    EXPECT_NE(X509_gmtime_adj(X509_getm_notAfter(out.cert.get()), 3600), nullptr);
    EXPECT_EQ(X509_set_pubkey(out.cert.get(), out.key.get()), 1);

    X509_NAME* name = X509_get_subject_name(out.cert.get());
    EXPECT_EQ(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("doq.test"),
                                         -1, -1, 0),
              1);
    EXPECT_EQ(X509_set_issuer_name(out.cert.get(), name), 1);

    X509V3_CTX v3ctx{};
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, out.cert.get(), out.cert.get(), nullptr, nullptr, 0);
    auto add_ext = [&](const int nid, const char* value) {
        X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &v3ctx, nid, value);
        ASSERT_NE(ext, nullptr);
        EXPECT_EQ(X509_add_ext(out.cert.get(), ext, -1), 1);
        X509_EXTENSION_free(ext);
    };
    add_ext(NID_basic_constraints, "critical,CA:TRUE");
    add_ext(NID_subject_alt_name, "DNS:doq.test,IP:127.0.0.1");

    EXPECT_GT(X509_sign(out.cert.get(), out.key.get(), EVP_sha256()), 0);

    out.pem_path =
        std::filesystem::temp_directory_path() / ("yaddnsc-doq-test-ca-" + std::to_string(::getpid()) + ".pem");
    const FilePtr file{std::fopen(out.pem_path.c_str(), "wb")};
    EXPECT_NE(file, nullptr);
    EXPECT_EQ(PEM_write_X509(file.get(), out.cert.get()), 1);
    return out;
}

int select_doq_alpn(SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in,
                    const unsigned int inlen, void*) noexcept {
    static constexpr unsigned char DOQ_ALPN[] = {3, 'd', 'o', 'q'};
    if (SSL_select_next_proto(const_cast<unsigned char**>(out), outlen, DOQ_ALPN, sizeof(DOQ_ALPN), in, inlen) ==
        OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

int select_non_doq_alpn(SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in,
                        const unsigned int inlen, void*) noexcept {
    static constexpr unsigned char H3_ALPN[] = {2, 'h', '3'};
    if (SSL_select_next_proto(const_cast<unsigned char**>(out), outlen, H3_ALPN, sizeof(H3_ALPN), in, inlen) ==
        OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

[[nodiscard]] std::vector<std::uint8_t> build_a_response(const std::span<const std::uint8_t> query,
                                                         const std::array<std::uint8_t, 4> ip) {
    std::size_t pos = 12;
    while (pos < query.size() && query[pos] != 0) {
        pos += 1U + query[pos];
    }
    const std::size_t question_end = pos + 1 + 4;

    std::vector<std::uint8_t> resp;
    resp.reserve(question_end + 16);
    resp.push_back(query[0]);
    resp.push_back(query[1]);
    resp.push_back(0x81);
    resp.push_back(0x80);
    resp.push_back(0x00);
    resp.push_back(0x01);
    resp.push_back(0x00);
    resp.push_back(0x01);
    resp.push_back(0x00);
    resp.push_back(0x00);
    resp.push_back(0x00);
    resp.push_back(0x00);
    resp.insert(resp.end(), query.begin() + 12, query.begin() + static_cast<std::ptrdiff_t>(question_end));
    resp.push_back(0xC0);
    resp.push_back(0x0C);
    resp.push_back(0x00);
    resp.push_back(0x01);
    resp.push_back(0x00);
    resp.push_back(0x01);
    resp.push_back(0x00);
    resp.push_back(0x00);
    resp.push_back(0x00);
    resp.push_back(0x3C);
    resp.push_back(0x00);
    resp.push_back(0x04);
    resp.insert(resp.end(), ip.begin(), ip.end());
    return resp;
}

[[nodiscard]] std::string extract_qname(const std::span<const std::uint8_t> query) {
    std::string name;
    std::size_t pos = 12;
    while (pos < query.size() && query[pos] != 0) {
        const std::size_t len = query[pos];
        ++pos;
        if (pos + len > query.size()) {
            break;
        }
        if (!name.empty()) {
            name.push_back('.');
        }
        name.append(reinterpret_cast<const char*>(query.data() + pos), len);
        pos += len;
    }
    return name;
}

enum class StreamActionKind { ANSWER, RESET_STREAM, SEND_OVERSIZED, CLOSE_CONN, SILENT };

struct ServerAction {
    StreamActionKind kind{StreamActionKind::ANSWER};
    std::uint64_t error_code{0};
    /// Hold until a sibling stream marked as a waiting/silent peer has arrived.
    bool wait_for_sibling{false};
    /// Hold until another stream has completed a non-ANSWER action (reset/oversized).
    bool wait_for_peer_action{false};
};

class LoopbackDoqServer {
public:
    using ActionHook = std::function<ServerAction(std::string_view qname, int request_index)>;

    LoopbackDoqServer(const EphemeralCert& cert, const std::array<std::uint8_t, 4> answer_ip,
                      ActionHook action_hook = {}, const SSL_CTX_alpn_select_cb_func alpn_cb = &select_doq_alpn)
        : answer_ip_(answer_ip), action_hook_(std::move(action_hook)) {
        ctx_.reset(SSL_CTX_new(OSSL_QUIC_server_method()));
        EXPECT_NE(ctx_, nullptr);
        EXPECT_EQ(SSL_CTX_use_certificate(ctx_.get(), cert.cert.get()), 1);
        EXPECT_EQ(SSL_CTX_use_PrivateKey(ctx_.get(), cert.key.get()), 1);
        SSL_CTX_set_alpn_select_cb(ctx_.get(), alpn_cb, nullptr);

        auto opened = net::detail::open_udp_socket(domain::AddressFamily::IPV4);
        EXPECT_TRUE(opened.has_value());
        fd_ = std::move(*opened);

        const auto loopback = *domain::InetAddress::parse("127.0.0.1");
        EXPECT_TRUE(net::detail::bind_local(fd_.get(), loopback, 0).has_value());
        const auto bound_port = net::detail::local_port(fd_.get());
        EXPECT_TRUE(bound_port.has_value());
        port_ = *bound_port;

        listener_.reset(SSL_new_listener(ctx_.get(), 0));
        EXPECT_NE(listener_, nullptr);
        EXPECT_EQ(SSL_set_fd(listener_.get(), fd_.get()), 1);
        EXPECT_EQ(SSL_set_blocking_mode(listener_.get(), 0), 1);
        EXPECT_EQ(SSL_listen(listener_.get()), 1);

        int wake_fds[2]{-1, -1};
        EXPECT_EQ(::pipe(wake_fds), 0);
        wake_read_.reset(wake_fds[0]);
        wake_write_.reset(wake_fds[1]);

        thread_ = std::jthread([this](const std::stop_token& stop) { run(stop); });
    }

    ~LoopbackDoqServer() {
        thread_.request_stop();
        if (wake_write_) {
            const char byte = 1;
            [[maybe_unused]] const auto wrote = ::write(wake_write_.get(), &byte, 1);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        // Release OpenSSL handles before closing fd_.
        listener_.reset();
        ctx_.reset();
        fd_.reset();
        wake_read_.reset();
        wake_write_.reset();
    }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    [[nodiscard]] int connection_count() const noexcept { return connection_count_.load(); }

    [[nodiscard]] int stream_count() const noexcept { return stream_count_.load(std::memory_order_acquire); }

private:
    struct PendingStream {
        SslPtr stream;
        std::vector<std::uint8_t> request;
        bool read_done{false};
        bool action_chosen{false};
        ServerAction action{};
        std::size_t oversized_written{0};
    };

    struct ActiveConn {
        SslPtr conn;
        bool closing{false};
        std::uint64_t close_error_code{0};
        std::vector<PendingStream> streams;
    };

    void run(const std::stop_token& stop) {
        std::vector<ActiveConn> conns;
        int request_index = 0;
        int completed_peer_actions = 0;
        int waiting_siblings = 0;
        while (!stop.stop_requested()) {
            int timeout_ms = -1;
            for (const auto& active : conns) {
                timeval tv{};
                int is_infinite = 1;
                if (SSL_get_event_timeout(active.conn.get(), &tv, &is_infinite) == 1 && is_infinite == 0) {
                    const long long ms = static_cast<long long>(tv.tv_sec) * 1000LL +
                                         (static_cast<long long>(tv.tv_usec) + 999LL) / 1000LL;
                    const int clamped = ms <= 0 ? 0 : static_cast<int>(std::min<long long>(ms, 1000));
                    if (timeout_ms < 0 || clamped < timeout_ms) {
                        timeout_ms = clamped;
                    }
                }
            }
            std::array<pollfd, 2> pfds{{
                {.fd = fd_.get(), .events = POLLIN, .revents = 0},
                {.fd = wake_read_.get(), .events = POLLIN, .revents = 0},
            }};
            (void) ::poll(pfds.data(), pfds.size(), timeout_ms);
            if (stop.stop_requested()) {
                break;
            }

            SSL_handle_events(listener_.get());
            while (SSL* raw_conn = SSL_accept_connection(listener_.get(), SSL_ACCEPT_CONNECTION_NO_BLOCK)) {
                SslPtr conn{raw_conn};
                SSL_set_blocking_mode(conn.get(), 0);
                SSL_set_incoming_stream_policy(conn.get(), SSL_INCOMING_STREAM_POLICY_ACCEPT, 0);
                connection_count_.fetch_add(1);
                conns.push_back(ActiveConn{.conn = std::move(conn), .streams = {}});
            }

            for (auto& active : conns) {
                SSL_handle_events(active.conn.get());
                while (SSL* raw_stream = SSL_accept_stream(active.conn.get(), SSL_ACCEPT_STREAM_NO_BLOCK)) {
                    active.streams.push_back(
                        PendingStream{.stream = SslPtr{raw_stream}, .request = {}, .read_done = false});
                }

                bool close_conn = false;
                for (auto it = active.streams.begin(); it != active.streams.end();) {
                    if (!it->read_done) {
                        std::array<std::uint8_t, 4096> buf{};
                        std::size_t n = 0;
                        int last_ok = 0;
                        for (;;) {
                            ERR_clear_error();
                            last_ok = SSL_read_ex(it->stream.get(), buf.data(), buf.size(), &n);
                            if (last_ok == 1 && n > 0) {
                                it->request.insert(it->request.end(), buf.begin(),
                                                   buf.begin() + static_cast<std::ptrdiff_t>(n));
                                continue;
                            }
                            break;
                        }
                        if (SSL_get_error(it->stream.get(), last_ok) == SSL_ERROR_ZERO_RETURN) {
                            it->read_done = true;
                        }
                        ERR_clear_error();
                    }

                    if (it->read_done) {
                        if (!it->action_chosen) {
                            it->action_chosen = true;
                            if (action_hook_ && it->request.size() >= 14) {
                                const auto query = std::span<const std::uint8_t>(it->request).subspan(2);
                                it->action = action_hook_(extract_qname(query), ++request_index);
                            }
                            if (it->action.wait_for_peer_action || it->action.kind == StreamActionKind::SILENT) {
                                ++waiting_siblings;
                            }
                        }

                        if (it->action.kind == StreamActionKind::SILENT) {
                            ++it;
                            continue;
                        }

                        if (it->action.wait_for_peer_action && completed_peer_actions == 0) {
                            ++it;
                            continue;
                        }

                        if (it->action.wait_for_sibling && waiting_siblings == 0) {
                            ++it;
                            continue;
                        }

                        if (it->action.kind == StreamActionKind::RESET_STREAM) {
                            const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = it->action.error_code};
                            [[maybe_unused]] const int reset_ok =
                                SSL_stream_reset(it->stream.get(), &reset_args, sizeof(reset_args));
                            SSL_handle_events(active.conn.get());
                            it = active.streams.erase(it);
                            SSL_handle_events(active.conn.get());
                            ++completed_peer_actions;
                            continue;
                        }

                        if (it->action.kind == StreamActionKind::SEND_OVERSIZED) {
                            // Stream > 65537 bytes across poll iterations so QUIC flow control never truncates it.
                            static const std::vector<std::uint8_t> oversized(70000U, std::uint8_t{0xAA});
                            bool done = false;
                            while (it->oversized_written < oversized.size()) {
                                ERR_clear_error();
                                std::size_t written = 0;
                                const int ok = SSL_write_ex(it->stream.get(), oversized.data() + it->oversized_written,
                                                            oversized.size() - it->oversized_written, &written);
                                SSL_handle_events(active.conn.get());
                                if (ok == 1 && written > 0) {
                                    it->oversized_written += written;
                                    continue;
                                }
                                const int ssl_err = SSL_get_error(it->stream.get(), ok);
                                ERR_clear_error();
                                if (ssl_err != SSL_ERROR_WANT_WRITE && ssl_err != SSL_ERROR_WANT_READ) {
                                    done = true;
                                }
                                break;
                            }
                            if (done || it->oversized_written >= oversized.size()) {
                                if (it->oversized_written >= oversized.size()) {
                                    [[maybe_unused]] const int concluded = SSL_stream_conclude(it->stream.get(), 0);
                                }
                                it = active.streams.erase(it);
                                SSL_handle_events(active.conn.get());
                                ++completed_peer_actions;
                            } else {
                                ++it;
                            }
                            continue;
                        }

                        if (it->action.kind == StreamActionKind::CLOSE_CONN) {
                            close_conn = true;
                            active.close_error_code = it->action.error_code;
                            break;
                        }

                        if (it->request.size() >= 14) {
                            const auto declared = support::bytes::read_u16_be(it->request);
                            if (it->request.size() == static_cast<std::size_t>(declared) + 2U) {
                                const auto query = std::span<const std::uint8_t>(it->request).subspan(2);
                                const auto resp = build_a_response(query, answer_ip_);
                                if (const auto framed = dns::frame_message(resp)) {
                                    ERR_clear_error();
                                    std::size_t written = 0;
                                    const int write_ok =
                                        SSL_write_ex(it->stream.get(), framed->data(), framed->size(), &written);
                                    if (write_ok == 1 && written == framed->size()) {
                                        // Publish the count before sending FIN so the client cannot
                                        // finish reading the response before stream_count() reflects it.
                                        stream_count_.fetch_add(1, std::memory_order_release);
                                        if (SSL_stream_conclude(it->stream.get(), 0) != 1) {
                                            stream_count_.fetch_sub(1, std::memory_order_release);
                                        }
                                    } else {
                                        const int ssl_err = SSL_get_error(it->stream.get(), write_ok);
                                        ERR_clear_error();
                                        if (ssl_err == SSL_ERROR_WANT_WRITE || ssl_err == SSL_ERROR_WANT_READ) {
                                            SSL_handle_events(active.conn.get());
                                            ++it;
                                            continue;
                                        }
                                    }
                                }
                            }
                        }
                        SSL_handle_events(active.conn.get());
                        it = active.streams.erase(it);
                    } else {
                        ++it;
                    }
                }

                if (close_conn || active.closing) {
                    // Close the connection without waiting to flush stream data
                    // before tearing down stream objects so OpenSSL emits
                    // CONNECTION_CLOSE immediately instead of preceding it with
                    // per-stream resets.
                    active.closing = true;
                    const SSL_SHUTDOWN_EX_ARGS shutdown_args{.quic_error_code = active.close_error_code,
                                                             .quic_reason = nullptr};
                    const int shutdown_ok = SSL_shutdown_ex(
                        active.conn.get(),
                        SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH | SSL_SHUTDOWN_FLAG_NO_BLOCK,
                        &shutdown_args, sizeof(shutdown_args));
                    SSL_handle_events(active.conn.get());
                    SSL_CONN_CLOSE_INFO close_info{};
                    if (shutdown_ok == 1 ||
                        SSL_get_conn_close_info(active.conn.get(), &close_info, sizeof(close_info)) == 1) {
                        active.closing = false;
                        active.streams.clear();
                    }
                }
            }
        }
    }

    std::array<std::uint8_t, 4> answer_ip_;
    ActionHook action_hook_;
    support::UniqueFd fd_;
    support::UniqueFd wake_read_;
    support::UniqueFd wake_write_;
    std::uint16_t port_{0};
    SslCtxPtr ctx_;
    SslPtr listener_;
    std::atomic<int> connection_count_{0};
    std::atomic<int> stream_count_{0};
    std::jthread thread_;
};

[[nodiscard]] net::HostResolver loopback_resolver() {
    const auto addr = *domain::InetAddress::parse("127.0.0.1");
    return [addr](std::string, std::optional<domain::AddressFamily>)
               -> coro::Task<std::expected<std::vector<domain::InetAddress>, domain::DnsErrorInfo>> {
        co_return std::vector<domain::InetAddress>{addr};
    };
}

TEST(DoqComponentTest, ResolvesOverLoopbackQuicWithVerifiedCertAndReusesConnection) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackDoqServer server(cert, {203, 0, 113, 99});

    auto tls_ctx =
        net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    dns::DoqOptions options;
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

    coro::Loop loop;
    const auto first = coro::run(loop, resolver.query("a.example.com", domain::RecordKind::A));
    ASSERT_TRUE(first.has_value()) << first.error().message;
    const auto parsed1 = dns::parse_strings(*first, "a.example.com", dns::RecordType::A);
    ASSERT_TRUE(parsed1.has_value());
    ASSERT_EQ(parsed1->records.size(), 1U);
    EXPECT_EQ(parsed1->records[0], "203.0.113.99");

    const auto second = coro::run(loop, resolver.query("b.example.com", domain::RecordKind::A));
    ASSERT_TRUE(second.has_value()) << second.error().message;
    const auto parsed2 = dns::parse_strings(*second, "b.example.com", dns::RecordType::A);
    ASSERT_TRUE(parsed2.has_value());
    ASSERT_EQ(parsed2->records.size(), 1U);
    EXPECT_EQ(parsed2->records[0], "203.0.113.99");

    EXPECT_EQ(server.connection_count(), 1);
    EXPECT_EQ(server.stream_count(), 2);
}

TEST(DoqComponentTest, FailsClosedWhenHostnameDoesNotMatchCertificate) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackDoqServer server(cert, {203, 0, 113, 99});

    auto tls_ctx =
        net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    dns::DoqOptions options;
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("wrong.example", server.port(), std::move(options));

    coro::Loop loop;
    const auto result = coro::run(loop, resolver.query("a.example.com", domain::RecordKind::A));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, domain::DnsError::CONNECTION);
    EXPECT_NE(result.error().message.find("TLS handshake"), std::string::npos);
}

TEST(DoqComponentTest, FailsClosedWhenServerAlpnDoesNotMatchDoq) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackDoqServer server(cert, {203, 0, 113, 99}, {}, &select_non_doq_alpn);

    auto tls_ctx =
        net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    dns::DoqOptions options;
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

    coro::Loop loop;
    const auto result = coro::run(loop, resolver.query("a.example.com", domain::RecordKind::A));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, domain::DnsError::CONNECTION);
}

TEST(DoqComponentTest, TimesOutCleanlyAgainstUnresponsiveUdpPort) {
    auto opened = net::detail::open_udp_socket(domain::AddressFamily::IPV4);
    ASSERT_TRUE(opened.has_value());
    const support::UniqueFd silent_udp = std::move(*opened);
    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    ASSERT_TRUE(net::detail::bind_local(silent_udp.get(), loopback, 0).has_value());
    const auto bound_port = net::detail::local_port(silent_udp.get());
    ASSERT_TRUE(bound_port.has_value());
    const std::uint16_t silent_port = *bound_port;

    auto tls_ctx = net::TlsContext::create(net::TlsTrustOptions{.verify_peer = false});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    const auto connect_budget = std::chrono::milliseconds{100};
    dns::DoqOptions options;
    options.policy.connect_budget = connect_budget;
    options.policy.attempt_budget = std::chrono::milliseconds{300};
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("127.0.0.1", silent_port, std::move(options));

    coro::ManualClock clock;
    coro::Loop loop{clock};
    const auto result = coro::run(loop, resolver.query("timeout.example", domain::RecordKind::A));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, domain::DnsError::RETRY);
    EXPECT_EQ(clock.now(), coro::TimePoint{connect_budget});
}

TEST(DoqComponentTest, MultiplexesConcurrentQueriesOverLoopbackQuic) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackDoqServer server(cert, {203, 0, 113, 88});

    auto tls_ctx =
        net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    dns::DoqOptions options;
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

    auto run_query = [](dns::DoqResolver& r, std::string h,
                        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) -> coro::Task<void> {
        out = co_await r.query(std::move(h), domain::RecordKind::A);
    };
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> first;
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> second;
    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_query(resolver, "mux1.example.com", first));
            group.spawn(run_query(resolver, "mux2.example.com", second));
            co_return;
        });
    }());

    ASSERT_TRUE(first.has_value()) << first.error().message;
    ASSERT_TRUE(second.has_value()) << second.error().message;
    const auto parsed1 = dns::parse_strings(*first, "mux1.example.com", dns::RecordType::A);
    const auto parsed2 = dns::parse_strings(*second, "mux2.example.com", dns::RecordType::A);
    ASSERT_TRUE(parsed1.has_value());
    ASSERT_TRUE(parsed2.has_value());
    ASSERT_EQ(parsed1->records.size(), 1U);
    ASSERT_EQ(parsed2->records.size(), 1U);
    EXPECT_EQ(parsed1->records[0], "203.0.113.88");
    EXPECT_EQ(parsed2->records[0], "203.0.113.88");
    EXPECT_EQ(server.connection_count(), 1);
    EXPECT_EQ(server.stream_count(), 2);
}

TEST(DoqComponentTest, IsolatesPeerStreamResetWithoutDroppingConcurrentQueryOrConnection) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackDoqServer server(cert, {203, 0, 113, 66}, [](const std::string_view qname, const int) -> ServerAction {
        if (qname == "keep.example.com") {
            return {.kind = StreamActionKind::ANSWER, .wait_for_peer_action = true};
        }
        if (qname == "reset-proto.example.com") {
            return {
                .kind = StreamActionKind::RESET_STREAM,
                .error_code = 0x02U,  // DOQ_PROTOCOL_ERROR
                .wait_for_sibling = true,
            };
        }
        if (qname == "reset-load.example.com") {
            return {.kind = StreamActionKind::RESET_STREAM, .error_code = 0x04U};  // DOQ_EXCESSIVE_LOAD
        }
        return {.kind = StreamActionKind::ANSWER};
    });

    auto tls_ctx =
        net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    dns::DoqOptions options;
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

    coro::Loop loop;
    // Establish the shared connection first so both concurrent streams multiplex on it.
    ASSERT_TRUE(coro::run(loop, resolver.query("warmup.example.com", domain::RecordKind::A)).has_value());
    EXPECT_EQ(server.connection_count(), 1);

    auto run_query = [](dns::DoqResolver& r, std::string h,
                        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) -> coro::Task<void> {
        out = co_await r.query(std::move(h), domain::RecordKind::A);
    };
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> kept;
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> reset_proto;
    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_query(resolver, "keep.example.com", kept));
            group.spawn(run_query(resolver, "reset-proto.example.com", reset_proto));
            co_return;
        });
    }());

    ASSERT_FALSE(reset_proto.has_value());
    EXPECT_EQ(reset_proto.error().code, domain::DnsError::PARSE);
    EXPECT_NE(reset_proto.error().message.find("DOQ_PROTOCOL_ERROR"), std::string::npos) << reset_proto.error().message;

    ASSERT_TRUE(kept.has_value()) << kept.error().message;
    const auto parsed_kept = dns::parse_strings(*kept, "keep.example.com", dns::RecordType::A);
    ASSERT_TRUE(parsed_kept.has_value());
    ASSERT_EQ(parsed_kept->records.size(), 1U);
    EXPECT_EQ(parsed_kept->records[0], "203.0.113.66");

    // A second peer stream reset with DOQ_EXCESSIVE_LOAD maps to RETRY while keeping the connection alive.
    const auto reset_load = coro::run(loop, resolver.query("reset-load.example.com", domain::RecordKind::A));
    ASSERT_FALSE(reset_load.has_value());
    EXPECT_EQ(reset_load.error().code, domain::DnsError::RETRY);
    EXPECT_NE(reset_load.error().message.find("DOQ_EXCESSIVE_LOAD"), std::string::npos) << reset_load.error().message;

    // Subsequent query must still reuse the exact same QUIC connection.
    const auto after = coro::run(loop, resolver.query("after.example.com", domain::RecordKind::A));
    ASSERT_TRUE(after.has_value()) << after.error().message;
    const auto parsed_after = dns::parse_strings(*after, "after.example.com", dns::RecordType::A);
    ASSERT_TRUE(parsed_after.has_value());
    ASSERT_EQ(parsed_after->records.size(), 1U);
    EXPECT_EQ(parsed_after->records[0], "203.0.113.66");

    EXPECT_EQ(server.connection_count(), 1);
    EXPECT_EQ(server.stream_count(), 3);
}

TEST(DoqComponentTest, DistinguishesPeerConnectionCloseFromStreamResetOverLoopbackQuic) {
    const EphemeralCert cert = generate_self_signed_cert();

    // 1. Peer closes a reused connection gracefully with DOQ_NO_ERROR -> client reconnects once and succeeds.
    {
        LoopbackDoqServer server(cert, {203, 0, 113, 71}, [](const std::string_view, const int idx) -> ServerAction {
            if (idx == 2) {
                return {.kind = StreamActionKind::CLOSE_CONN, .error_code = 0x00U};  // DOQ_NO_ERROR
            }
            return {.kind = StreamActionKind::ANSWER};
        });

        auto tls_ctx =
            net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
        ASSERT_TRUE(tls_ctx.has_value());
        auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
        ASSERT_TRUE(quic_ctx.has_value());

        dns::DoqOptions options;
        options.quic_context = *quic_ctx;
        options.resolve = loopback_resolver();
        dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

        coro::Loop loop;
        ASSERT_TRUE(coro::run(loop, resolver.query("one.example.com", domain::RecordKind::A)).has_value());
        const auto repaired = coro::run(loop, resolver.query("two.example.com", domain::RecordKind::A));
        ASSERT_TRUE(repaired.has_value()) << repaired.error().message;
        EXPECT_EQ(server.connection_count(), 2);
        EXPECT_EQ(server.stream_count(), 2);
    }

    // 2. Peer closes connection with DOQ_EXCESSIVE_LOAD -> client drops dead connection and returns RETRY
    //    without immediate repair; the next query opens a fresh connection and succeeds.
    {
        LoopbackDoqServer server(cert, {203, 0, 113, 72}, [](const std::string_view, const int idx) -> ServerAction {
            if (idx == 2) {
                return {.kind = StreamActionKind::CLOSE_CONN, .error_code = 0x04U};  // DOQ_EXCESSIVE_LOAD
            }
            return {.kind = StreamActionKind::ANSWER};
        });

        auto tls_ctx =
            net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
        ASSERT_TRUE(tls_ctx.has_value());
        auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
        ASSERT_TRUE(quic_ctx.has_value());

        dns::DoqOptions options;
        options.quic_context = *quic_ctx;
        options.resolve = loopback_resolver();
        dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

        coro::Loop loop;
        ASSERT_TRUE(coro::run(loop, resolver.query("one.example.com", domain::RecordKind::A)).has_value());
        const auto overloaded = coro::run(loop, resolver.query("two.example.com", domain::RecordKind::A));
        ASSERT_FALSE(overloaded.has_value());
        EXPECT_EQ(overloaded.error().code, domain::DnsError::RETRY);
        EXPECT_NE(overloaded.error().message.find("DOQ_EXCESSIVE_LOAD"), std::string::npos)
            << overloaded.error().message;
        EXPECT_EQ(server.connection_count(), 1);

        const auto recovered = coro::run(loop, resolver.query("three.example.com", domain::RecordKind::A));
        ASSERT_TRUE(recovered.has_value()) << recovered.error().message;
        EXPECT_EQ(server.connection_count(), 2);
        EXPECT_EQ(server.stream_count(), 2);
    }
}

TEST(DoqComponentTest, OversizedAndCancelledStreamsDoNotPoisonSiblingStreams) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackDoqServer server(cert, {203, 0, 113, 67}, [](const std::string_view qname, const int) -> ServerAction {
        if (qname == "keep.example.com") {
            return {.kind = StreamActionKind::ANSWER, .wait_for_peer_action = true};
        }
        if (qname == "oversized.example.com") {
            return {.kind = StreamActionKind::SEND_OVERSIZED, .wait_for_sibling = true};
        }
        if (qname == "cancel-me.example.com") {
            return {.kind = StreamActionKind::SILENT};
        }
        return {.kind = StreamActionKind::ANSWER};
    });

    auto tls_ctx =
        net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    dns::DoqOptions options;
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

    coro::Loop loop;
    ASSERT_TRUE(coro::run(loop, resolver.query("warmup.example.com", domain::RecordKind::A)).has_value());
    EXPECT_EQ(server.connection_count(), 1);

    // 1. Concurrent oversized stream must abort only itself without poisoning sibling SSL_get_error() state.
    auto run_query = [](dns::DoqResolver& r, std::string h,
                        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) -> coro::Task<void> {
        out = co_await r.query(std::move(h), domain::RecordKind::A);
    };
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> kept;
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> oversized;
    coro::run(loop, [&]() -> coro::Task<void> {
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_query(resolver, "keep.example.com", kept));
            group.spawn(run_query(resolver, "oversized.example.com", oversized));
            co_return;
        });
    }());

    ASSERT_FALSE(oversized.has_value());
    EXPECT_EQ(oversized.error().code, domain::DnsError::PARSE);
    ASSERT_TRUE(kept.has_value()) << kept.error().message;
    EXPECT_EQ(server.connection_count(), 1);

    // 2. Cancelling a stream after send-side FIN must not poison the OpenSSL error queue for subsequent streams.
    bool cancel_triggered = false;
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> trigger_result;
    auto run_cancellable = [](dns::DoqResolver& r, coro::CancelScope*& scope_slot,
                              bool& cancelled) -> coro::Task<void> {
        const auto outcome = co_await coro::with_cancel_scope(
            [&r, &scope_slot](coro::CancelScope& scope)
                -> coro::Task<std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>> {
                struct ScopeSlotGuard {
                    coro::CancelScope*& slot;
                    ~ScopeSlotGuard() noexcept { slot = nullptr; }
                } slot_guard{scope_slot};
                scope_slot = &scope;
                co_return co_await r.query("cancel-me.example.com", domain::RecordKind::A);
            });
        cancelled = outcome.cancelled;
    };
    auto run_trigger = [](dns::DoqResolver& r, coro::CancelScope*& scope_slot,
                          std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) -> coro::Task<void> {
        out = co_await r.query("trigger.example.com", domain::RecordKind::A);
        if (scope_slot != nullptr) {
            scope_slot->cancel();
        }
    };
    coro::run(loop, [&]() -> coro::Task<void> {
        coro::CancelScope* cancel_scope = nullptr;
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_cancellable(resolver, cancel_scope, cancel_triggered));
            group.spawn(run_trigger(resolver, cancel_scope, trigger_result));
            co_return;
        });
    }());

    EXPECT_TRUE(cancel_triggered);
    ASSERT_TRUE(trigger_result.has_value()) << trigger_result.error().message;

    const auto after_cancel = coro::run(loop, resolver.query("after-cancel.example.com", domain::RecordKind::A));
    ASSERT_TRUE(after_cancel.has_value()) << after_cancel.error().message;
    EXPECT_EQ(server.connection_count(), 1);
}

TEST(DoqComponentTest, ConnectionFailureAndCloseWakeSiblingParkedInIoPump) {
    const EphemeralCert cert = generate_self_signed_cert();
    std::atomic<bool> parked_once_seen{false};
    LoopbackDoqServer server(cert, {203, 0, 113, 68},
                             [&parked_once_seen](const std::string_view qname, const int) -> ServerAction {
                                 if (qname == "parked.example.com") {
                                     return {.kind = StreamActionKind::SILENT};
                                 }
                                 if (qname == "parked-once.example.com") {
                                     if (!parked_once_seen.exchange(true, std::memory_order_acq_rel)) {
                                         return {.kind = StreamActionKind::SILENT};
                                     }
                                     return {.kind = StreamActionKind::ANSWER};
                                 }
                                 if (qname == "close-conn.example.com") {
                                     return {
                                         .kind = StreamActionKind::CLOSE_CONN,
                                         .error_code = 0x04U,  // DOQ_EXCESSIVE_LOAD
                                         .wait_for_sibling = true,
                                     };
                                 }
                                 return {.kind = StreamActionKind::ANSWER};
                             });

    auto tls_ctx =
        net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    auto run_query = [](dns::DoqResolver& r, std::string h,
                        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) -> coro::Task<void> {
        out = co_await r.query(std::move(h), domain::RecordKind::A);
    };

    // 1. Peer CONNECTION_CLOSE wakes both the failing stream and a silent sibling parked in pump_io().
    {
        dns::DoqOptions options;
        options.quic_context = *quic_ctx;
        options.resolve = loopback_resolver();
        dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

        coro::Loop loop;
        ASSERT_TRUE(coro::run(loop, resolver.query("warmup.example.com", domain::RecordKind::A)).has_value());

        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> parked;
        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> closer;
        coro::run(loop, [&]() -> coro::Task<void> {
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_query(resolver, "parked.example.com", parked));
                group.spawn(run_query(resolver, "close-conn.example.com", closer));
                co_return;
            });
        }());

        ASSERT_FALSE(parked.has_value());
        ASSERT_FALSE(closer.has_value());
        EXPECT_EQ(parked.error().code, domain::DnsError::RETRY);
        EXPECT_EQ(closer.error().code, domain::DnsError::RETRY);
    }

    // 2. Local QuicConnection::close() wakes a sibling stream parked in pump_io() without waiting for attempt timeout.
    {
        class ObservingQuicFactory final : public net::QuicConnectionFactory {
        public:
            std::unique_ptr<net::QuicConnection> create_quic(const domain::InetAddress address,
                                                             const std::uint16_t port,
                                                             const net::ConnectOptions& options,
                                                             const net::TlsOptions& tls_options,
                                                             std::shared_ptr<const net::QuicContext> quic_context,
                                                             const net::QuicOptions& quic_options) override {
                ++created_count;
                auto conn =
                    inner_.create_quic(address, port, options, tls_options, std::move(quic_context), quic_options);
                last_connection = conn.get();
                return conn;
            }

            int created_count{0};
            net::QuicConnection* last_connection{nullptr};

        private:
            net::DefaultQuicConnectionFactory inner_;
        };

        auto factory = std::make_shared<ObservingQuicFactory>();
        dns::DoqOptions options;
        options.quic_context = *quic_ctx;
        options.resolve = loopback_resolver();
        options.factory = factory;
        dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

        coro::Loop loop;
        ASSERT_TRUE(coro::run(loop, resolver.query("warmup.example.com", domain::RecordKind::A)).has_value());
        ASSERT_NE(factory->last_connection, nullptr);
        EXPECT_EQ(factory->created_count, 1);

        auto run_ping_then_close =
            [](dns::DoqResolver& r, net::QuicConnection* conn,
               std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) -> coro::Task<void> {
            out = co_await r.query("ping.example.com", domain::RecordKind::A);
            conn->close();
        };

        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> parked;
        std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> ping;
        coro::run(loop, [&]() -> coro::Task<void> {
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_query(resolver, "parked-once.example.com", parked));
                group.spawn(run_ping_then_close(resolver, factory->last_connection, ping));
                co_return;
            });
        }());

        ASSERT_TRUE(ping.has_value()) << ping.error().message;
        ASSERT_TRUE(parked.has_value()) << parked.error().message;
        EXPECT_EQ(factory->created_count, 2);
    }
}

}  // namespace
