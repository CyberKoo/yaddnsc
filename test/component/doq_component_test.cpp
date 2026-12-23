//
// Component test for DNS over QUIC (RFC 9250) over real loopback UDP using
// OpenSSL 3.5's QUIC server API (OSSL_QUIC_server_method).
//

#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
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
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <unistd.h>

#include "coro/loop.h"
#include "coro/run.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "domain/dns/record_kind.h"
#include "domain/error/dns_error.h"
#include "domain/network/address_family.h"
#include "domain/network/inet_address.h"
#include "infrastructure/dns/codec/framing.h"
#include "infrastructure/dns/codec/parser.h"
#include "infrastructure/dns/endpoint/policy.h"
#include "infrastructure/dns/resolver/doq.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/tls/context.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/socket_ops.h"
#include "support/util/bytes.hpp"
#include "support/util/fd.hpp"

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

class LoopbackDoqServer {
public:
    LoopbackDoqServer(const EphemeralCert& cert, const std::array<std::uint8_t, 4> answer_ip) : answer_ip_(answer_ip) {
        ctx_.reset(SSL_CTX_new(OSSL_QUIC_server_method()));
        EXPECT_NE(ctx_, nullptr);
        EXPECT_EQ(SSL_CTX_use_certificate(ctx_.get(), cert.cert.get()), 1);
        EXPECT_EQ(SSL_CTX_use_PrivateKey(ctx_.get(), cert.key.get()), 1);
        SSL_CTX_set_alpn_select_cb(ctx_.get(), &select_doq_alpn, nullptr);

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

        thread_ = std::jthread([this](const std::stop_token& stop) { run(stop); });
    }

    ~LoopbackDoqServer() {
        thread_.request_stop();
        if (thread_.joinable()) {
            thread_.join();
        }
        // Release OpenSSL handles before closing fd_.
        listener_.reset();
        ctx_.reset();
        fd_.reset();
    }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    [[nodiscard]] int connection_count() const noexcept { return connection_count_.load(); }

    [[nodiscard]] int stream_count() const noexcept { return stream_count_.load(std::memory_order_acquire); }

private:
    struct PendingStream {
        SslPtr stream;
        std::vector<std::uint8_t> request;
        bool read_done{false};
    };

    struct ActiveConn {
        SslPtr conn;
        std::vector<PendingStream> streams;
    };

    void run(const std::stop_token& stop) {
        std::vector<ActiveConn> conns;
        while (!stop.stop_requested()) {
            pollfd pfd{.fd = fd_.get(), .events = POLLIN, .revents = 0};
            (void) ::poll(&pfd, 1, 10);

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

                for (auto it = active.streams.begin(); it != active.streams.end();) {
                    if (!it->read_done) {
                        std::array<std::uint8_t, 4096> buf{};
                        std::size_t n = 0;
                        int last_ok = 0;
                        while ((last_ok = SSL_read_ex(it->stream.get(), buf.data(), buf.size(), &n)) == 1 && n > 0) {
                            it->request.insert(it->request.end(), buf.begin(),
                                               buf.begin() + static_cast<std::ptrdiff_t>(n));
                        }
                        if (SSL_get_error(it->stream.get(), last_ok) == SSL_ERROR_ZERO_RETURN) {
                            it->read_done = true;
                        }
                    }

                    if (it->read_done) {
                        if (it->request.size() >= 14) {
                            const auto declared = Utils::Bytes::read_u16_be(it->request);
                            if (it->request.size() == static_cast<std::size_t>(declared) + 2U) {
                                const auto query = std::span<const std::uint8_t>(it->request).subspan(2);
                                const auto resp = build_a_response(query, answer_ip_);
                                if (const auto framed = dns::frame_message(resp)) {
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
            }
        }
    }

    std::array<std::uint8_t, 4> answer_ip_;
    Utils::UniqueFd fd_;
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

    dns::DoqEndpointOptions options;
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("doq.test", server.port(), std::move(options));

    coro::Loop loop;
    const auto first = coro::run(loop, resolver.query("a.example.com", domain::RecordKind::A));
    ASSERT_TRUE(first.has_value()) << first.error().message;
    const auto parsed1 = dns::RecordParser::parse_strings(*first, "a.example.com", dns::RecordType::A);
    ASSERT_EQ(parsed1.records.size(), 1U);
    EXPECT_EQ(parsed1.records[0], "203.0.113.99");

    const auto second = coro::run(loop, resolver.query("b.example.com", domain::RecordKind::A));
    ASSERT_TRUE(second.has_value()) << second.error().message;
    const auto parsed2 = dns::RecordParser::parse_strings(*second, "b.example.com", dns::RecordType::A);
    ASSERT_EQ(parsed2.records.size(), 1U);
    EXPECT_EQ(parsed2.records[0], "203.0.113.99");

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

    dns::DoqEndpointOptions options;
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("wrong.example", server.port(), std::move(options));

    coro::Loop loop;
    const auto result = coro::run(loop, resolver.query("a.example.com", domain::RecordKind::A));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, domain::DnsError::CONNECTION);
}

TEST(DoqComponentTest, TimesOutCleanlyAgainstUnresponsiveUdpPort) {
    auto opened = net::detail::open_udp_socket(domain::AddressFamily::IPV4);
    ASSERT_TRUE(opened.has_value());
    const Utils::UniqueFd silent_udp = std::move(*opened);
    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    ASSERT_TRUE(net::detail::bind_local(silent_udp.get(), loopback, 0).has_value());
    const auto bound_port = net::detail::local_port(silent_udp.get());
    ASSERT_TRUE(bound_port.has_value());
    const std::uint16_t silent_port = *bound_port;

    auto tls_ctx = net::TlsContext::create(net::TlsTrustOptions{.verify_peer = false});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    dns::DoqEndpointOptions options;
    options.policy.connect_budget = std::chrono::milliseconds{100};
    options.policy.attempt_budget = std::chrono::milliseconds{300};
    options.quic_context = *quic_ctx;
    options.resolve = loopback_resolver();
    dns::DoqResolver resolver("127.0.0.1", silent_port, std::move(options));

    coro::Loop loop;
    const auto result = coro::run(loop, resolver.query("timeout.example", domain::RecordKind::A));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, domain::DnsError::RETRY);
}

TEST(DoqComponentTest, MultiplexesConcurrentQueriesOverLoopbackQuic) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackDoqServer server(cert, {203, 0, 113, 88});

    auto tls_ctx =
        net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
    ASSERT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    ASSERT_TRUE(quic_ctx.has_value());

    dns::DoqEndpointOptions options;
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
    const auto parsed1 = dns::RecordParser::parse_strings(*first, "mux1.example.com", dns::RecordType::A);
    const auto parsed2 = dns::RecordParser::parse_strings(*second, "mux2.example.com", dns::RecordType::A);
    ASSERT_EQ(parsed1.records.size(), 1U);
    ASSERT_EQ(parsed2.records.size(), 1U);
    EXPECT_EQ(parsed1.records[0], "203.0.113.88");
    EXPECT_EQ(parsed2.records[0], "203.0.113.88");
    EXPECT_EQ(server.connection_count(), 1);
    EXPECT_EQ(server.stream_count(), 2);
}

}  // namespace
