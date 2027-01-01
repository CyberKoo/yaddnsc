//
// Component test for runtime-loaded HTTP/2 over real loopback OpenSSL TLS.
//
// Exercises ALPN negotiation ({h2, http/1.1}), HTTP/2 multiplexing over one
// TLS connection, fallback to HTTP/1.1, explicit HttpVersion::V2 rejection,
// and concurrent DoH A/AAAA queries over one HTTP/2 connection.
//

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "../unit/infrastructure/http/h2_test_peer.hpp"
#include "coro/coro.h"
#include "domain/dns/record_kind.h"
#include "infrastructure/dns/codec/parser.h"
#include "support/uri/uri.h"
#include "infrastructure/dns/resolver/doh.h"
#include "infrastructure/http/connection_pool.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/exchange.h"
#include "infrastructure/http/h2_runtime.h"
#include "infrastructure/http/types.h"
#include "infrastructure/network/tls/context.h"

namespace {

struct SslCtxDeleter {
    void operator()(SSL_CTX* p) const noexcept { SSL_CTX_free(p); }
};
struct SslDeleter {
    void operator()(SSL* p) const noexcept { SSL_free(p); }
};
struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const noexcept { EVP_PKEY_free(p); }
};
struct X509Deleter {
    void operator()(X509* p) const noexcept { X509_free(p); }
};

std::string build_doh_answer(const std::string& query) {
    if (query.size() < 12) {
        return {};
    }
    // Find end of QNAME.
    std::size_t off = 12;
    while (off < query.size() && query[off] != 0) {
        off += 1U + static_cast<unsigned char>(query[off]);
    }
    if (off + 5 > query.size()) {
        return {};
    }
    const std::size_t qend = off + 5;
    const std::uint16_t qtype =
        static_cast<std::uint16_t>((static_cast<unsigned char>(query[off + 1]) << 8U) |
                                   static_cast<unsigned char>(query[off + 2]));

    std::string resp;
    resp.reserve(qend + 32);
    // Header: copy ID, set QR=1, RD=1, RA=1, QDCOUNT=1, ANCOUNT=1.
    resp.push_back(query[0]);
    resp.push_back(query[1]);
    resp.push_back(static_cast<char>(0x81));
    resp.push_back(static_cast<char>(0x80));
    resp.append("\x00\x01\x00\x01\x00\x00\x00\x00", 8);
    resp.append(query.data() + 12, qend - 12);
    // Answer: pointer to offset 12, qtype, class IN, TTL=60.
    resp.append("\xc0\x0c", 2);
    resp.push_back(static_cast<char>((qtype >> 8U) & 0xffU));
    resp.push_back(static_cast<char>(qtype & 0xffU));
    resp.append("\x00\x01\x00\x00\x00\x3c", 6);
    if (qtype == 1) {
        resp.append("\x00\x04", 2);
        resp.append("\xc6\x33\x64\x2a", 4);  // 198.51.100.42
    } else {
        resp.append("\x00\x10", 2);
        resp.append("\x20\x01\x0d\xb8\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x42", 16);  // 2001:db8::42
    }
    return resp;
}

std::string_view peer_path(const test_h2::PeerRequest& req) {
    const auto it = req.headers.find(":path");
    return it != req.headers.end() ? std::string_view(it->second) : std::string_view{};
}

int alpn_select_h2_or_h1(SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in,
                         const unsigned int inlen, void* arg) {
    const bool allow_h2 = *static_cast<const bool*>(arg);
    static constexpr unsigned char H2_AND_H1[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    static constexpr unsigned char H1_ONLY[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    const unsigned char* server = allow_h2 ? H2_AND_H1 : H1_ONLY;
    const unsigned int server_len = allow_h2 ? sizeof(H2_AND_H1) : sizeof(H1_ONLY);
    if (SSL_select_next_proto(const_cast<unsigned char**>(out), outlen, server, server_len, in, inlen) ==
        OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

class LoopbackTlsServer final {
public:
    LoopbackTlsServer(std::shared_ptr<const http::H2Runtime> runtime, const bool offer_h2)
        : runtime_(std::move(runtime)), offer_h2_(offer_h2) {
        init_cert_and_ctx();
        init_socket();
        thread_ = std::jthread([this](std::stop_token st) { accept_loop(st); });
    }

    ~LoopbackTlsServer() {
        thread_.request_stop();
        if (thread_.joinable()) {
            thread_.join();
        }
        for (auto& worker : workers_) {
            worker.request_stop();
        }
        workers_.clear();
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        std::error_code ec;
        std::filesystem::remove(cert_path_, ec);
    }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] const std::string& cert_path() const noexcept { return cert_path_; }
    [[nodiscard]] int accepted_connections() const noexcept { return accepted_.load(); }

private:
    void init_cert_and_ctx() {
        std::unique_ptr<EVP_PKEY, EvpPkeyDeleter> key{EVP_EC_gen("prime256v1")};
        ASSERT_NE(key, nullptr);

        std::unique_ptr<X509, X509Deleter> cert{X509_new()};
        ASSERT_NE(cert, nullptr);
        X509_set_version(cert.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60);
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
        X509_set_pubkey(cert.get(), key.get());

        X509_NAME* name = X509_get_subject_name(cert.get());
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("127.0.0.1"), -1,
                                   -1, 0);
        X509_set_issuer_name(cert.get(), name);

        X509V3_CTX v3ctx{};
        X509V3_set_ctx_nodb(&v3ctx);
        X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
        X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name, "IP:127.0.0.1");
        ASSERT_NE(ext, nullptr);
        X509_add_ext(cert.get(), ext, -1);
        X509_EXTENSION_free(ext);
        ASSERT_GT(X509_sign(cert.get(), key.get(), EVP_sha256()), 0);

        auto tmp = std::filesystem::temp_directory_path() /
                   ("yaddnsc_h2_cert_" + std::to_string(::getpid()) + "_" +
                    std::to_string(reinterpret_cast<std::uintptr_t>(this)) + ".pem");
        cert_path_ = tmp.string();
        FILE* fp = std::fopen(cert_path_.c_str(), "wb");
        ASSERT_NE(fp, nullptr);
        PEM_write_X509(fp, cert.get());
        std::fclose(fp);

        ctx_.reset(SSL_CTX_new(TLS_server_method()));
        ASSERT_NE(ctx_, nullptr);
        ASSERT_EQ(SSL_CTX_use_certificate(ctx_.get(), cert.get()), 1);
        ASSERT_EQ(SSL_CTX_use_PrivateKey(ctx_.get(), key.get()), 1);
        SSL_CTX_set_alpn_select_cb(ctx_.get(), &alpn_select_h2_or_h1, &offer_h2_);
    }

    void init_socket() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        ASSERT_GE(listen_fd_, 0);
        int reuse = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ASSERT_EQ(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        socklen_t len = sizeof(addr);
        ASSERT_EQ(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len), 0);
        port_ = ntohs(addr.sin_port);
        ASSERT_EQ(::listen(listen_fd_, 16), 0);
    }

    void accept_loop(std::stop_token st) {
        while (!st.stop_requested()) {
            pollfd pfd{.fd = listen_fd_, .events = POLLIN, .revents = 0};
            const int pr = ::poll(&pfd, 1, 20);
            if (pr <= 0) {
                continue;
            }
            const int client_fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (client_fd < 0) {
                continue;
            }
            accepted_.fetch_add(1);
            workers_.emplace_back([this, client_fd](std::stop_token wst) { handle_client(client_fd, wst); });
        }
    }

    void handle_client(const int fd, std::stop_token st) {
        std::unique_ptr<SSL, SslDeleter> ssl{SSL_new(ctx_.get())};
        SSL_set_fd(ssl.get(), fd);
        if (SSL_accept(ssl.get()) != 1) {
            ::close(fd);
            return;
        }
        const unsigned char* alpn = nullptr;
        unsigned int alpn_len = 0;
        SSL_get0_alpn_selected(ssl.get(), &alpn, &alpn_len);
        const std::string_view proto =
            (alpn != nullptr) ? std::string_view{reinterpret_cast<const char*>(alpn), alpn_len} : std::string_view{};

        if (proto == "h2") {
            serve_h2(ssl.get(), fd, st);
        } else {
            serve_h1(ssl.get());
        }
        SSL_shutdown(ssl.get());
        ::close(fd);
    }

    void serve_h1(SSL* ssl) {
        std::string req;
        std::array<char, 1024> buf{};
        while (req.find("\r\n\r\n") == std::string::npos) {
            const int n = SSL_read(ssl, buf.data(), static_cast<int>(buf.size()));
            if (n <= 0) {
                return;
            }
            req.append(buf.data(), static_cast<std::size_t>(n));
        }
        constexpr std::string_view RESP =
            "HTTP/1.1 200 OK\r\nContent-Length: 10\r\nConnection: close\r\n\r\nfrom-http1";
        SSL_write(ssl, RESP.data(), static_cast<int>(RESP.size()));
    }

    void serve_h2(SSL* ssl, const int fd, std::stop_token st) {
        auto peer = test_h2::InMemoryServerPeer::create(runtime_);
        if (!peer) {
            return;
        }
        peer->set_on_request([](test_h2::InMemoryServerPeer& srv, const test_h2::PeerRequest& req) {
            const std::string_view path = peer_path(req);
            if (path == "/dns-query") {
                const std::string answer = build_doh_answer(req.body);
                srv.send_response(req.stream_id, test_h2::PeerResponse{
                                                     .status = "200",
                                                     .headers = {{"content-type", "application/dns-message"}},
                                                     .body = answer,
                                                     .trailers = {},
                                                     .defer_headers = false,
                                                 });
                return;
            }
            srv.send_response(req.stream_id, test_h2::PeerResponse{
                                                 .status = "200",
                                                 .headers = {{"content-type", "text/plain"}},
                                                 .body = "h2:" + std::string(path),
                                                 .trailers = {},
                                                 .defer_headers = false,
                                             });
        });

        auto flush_ssl = [&]() {
            auto out = peer->flush();
            std::size_t off = 0;
            while (off < out.size()) {
                const int w = SSL_write(ssl, out.data() + off, static_cast<int>(out.size() - off));
                if (w <= 0) {
                    return false;
                }
                off += static_cast<std::size_t>(w);
            }
            return true;
        };
        if (!flush_ssl()) {
            return;
        }

        std::array<std::uint8_t, 16384> buf{};
        while (!st.stop_requested()) {
            if (SSL_pending(ssl) == 0) {
                pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
                const int pr = ::poll(&pfd, 1, 20);
                if (pr <= 0) {
                    continue;
                }
            }
            const int n = SSL_read(ssl, buf.data(), static_cast<int>(buf.size()));
            if (n <= 0) {
                break;
            }
            if (!peer->receive({buf.data(), static_cast<std::size_t>(n)})) {
                break;
            }
            if (!flush_ssl()) {
                break;
            }
        }
    }

    std::shared_ptr<const http::H2Runtime> runtime_;
    bool offer_h2_{true};
    std::string cert_path_;
    std::unique_ptr<SSL_CTX, SslCtxDeleter> ctx_;
    int listen_fd_{-1};
    std::uint16_t port_{0};
    std::atomic<int> accepted_{0};
    std::jthread thread_;
    std::vector<std::jthread> workers_;
};

std::shared_ptr<const net::TlsContext> client_tls_context(const std::string& cert_path) {
    auto ctx = net::TlsContext::create(net::TlsTrustOptions{.ca_bundle = cert_path});
    EXPECT_TRUE(ctx.has_value());
    return ctx ? *ctx : nullptr;
}

coro::Task<void> run_get(std::string url, const http::Options& opts, http::ConnectionPool& pool,
                         std::optional<std::expected<http::Response, http::Error>>& out) {
    out.emplace(co_await http::exchange(std::move(url), http::Request{}, opts, &pool));
}

coro::Task<void> run_doh_query(dns::DohResolver& resolver, std::string host, const domain::RecordKind kind,
                               std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo>& out) {
    out = co_await resolver.query(std::move(host), kind);
}

TEST(H2Component, HttpsAuto_NegotiatesH2AndMultiplexesOverOneTlsConnection) {
    auto rt = http::H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    LoopbackTlsServer server{rt, /*offer_h2=*/true};
    http::Options opts;
    opts.h2_runtime = rt;
    opts.tls_context = client_tls_context(server.cert_path());
    ASSERT_NE(opts.tls_context, nullptr);

    http::ConnectionPool pool;
    const std::string base = "https://127.0.0.1:" + std::to_string(server.port());
    std::optional<std::expected<http::Response, http::Error>> r1;
    std::optional<std::expected<http::Response, http::Error>> r2;
    std::optional<std::expected<http::Response, http::Error>> r3;

    coro::run([&]() -> coro::Task<void> {
        // Warm the pool once (concurrent cold-start dial coalescing is Phase 2).
        auto warm = co_await http::exchange(base + "/warm", http::Request{}, opts, &pool);
        EXPECT_TRUE(warm.has_value() && warm->text() == "h2:/warm");
        co_await coro::with_nursery([&](coro::Nursery& nursery) -> coro::Task<void> {
            nursery.spawn(run_get(base + "/one", opts, pool, r1));
            nursery.spawn(run_get(base + "/two", opts, pool, r2));
            nursery.spawn(run_get(base + "/three", opts, pool, r3));
            co_return;
        });
    }());

    ASSERT_TRUE(r1.has_value() && r2.has_value() && r3.has_value());
    ASSERT_TRUE(r1->has_value() && r2->has_value() && r3->has_value());
    EXPECT_EQ((*r1)->text(), "h2:/one");
    EXPECT_EQ((*r2)->text(), "h2:/two");
    EXPECT_EQ((*r3)->text(), "h2:/three");
    EXPECT_EQ(server.accepted_connections(), 1);
}

TEST(H2Component, HttpsAuto_FallsBackToHttp1WhenServerOffersOnlyHttp1) {
    auto rt = http::H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    LoopbackTlsServer server{rt, /*offer_h2=*/false};
    http::Options opts;
    opts.h2_runtime = rt;
    opts.tls_context = client_tls_context(server.cert_path());
    ASSERT_NE(opts.tls_context, nullptr);

    http::ConnectionPool pool;
    const std::string url = "https://127.0.0.1:" + std::to_string(server.port()) + "/fallback";
    auto res = coro::run(http::exchange(url, http::Request{}, opts, &pool));
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->text(), "from-http1");
}

TEST(H2Component, ExplicitV2_FailsClosedWhenServerOffersOnlyHttp1) {
    auto rt = http::H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    LoopbackTlsServer server{rt, /*offer_h2=*/false};
    http::Options opts;
    opts.version = http::HttpVersion::V2;
    opts.h2_runtime = rt;
    opts.tls_context = client_tls_context(server.cert_path());
    ASSERT_NE(opts.tls_context, nullptr);

    http::ConnectionPool pool;
    const std::string url = "https://127.0.0.1:" + std::to_string(server.port()) + "/only-h2";
    auto res = coro::run(http::exchange(url, http::Request{}, opts, &pool));
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, http::ErrorCode::TLS_HANDSHAKE_FAILED);
}

TEST(H2Component, DohResolver_MultiplexesDnsQueriesOverHttp2) {
    auto rt = http::H2Runtime::load_default();
    if (!rt) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 unavailable";
    }
    LoopbackTlsServer server{rt, /*offer_h2=*/true};
    http::Options opts;
    opts.h2_runtime = rt;
    opts.tls_context = client_tls_context(server.cert_path());
    ASSERT_NE(opts.tls_context, nullptr);

    const std::string endpoint_url = "https://127.0.0.1:" + std::to_string(server.port()) + "/dns-query";
    auto uri = support::Uri::parse(endpoint_url);
    ASSERT_TRUE(uri.has_value());
    dns::DohResolver resolver{*uri, std::move(opts)};

    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> a_res;
    std::expected<std::vector<std::uint8_t>, domain::DnsErrorInfo> aaaa_res;
    coro::run([&]() -> coro::Task<void> {
        // Warm the DoH connection once (cold-start dial coalescing is Phase 2).
        auto warm = co_await resolver.query("yaddnsc.test", domain::RecordKind::A);
        EXPECT_TRUE(warm.has_value());
        co_await coro::with_nursery([&](coro::Nursery& nursery) -> coro::Task<void> {
            nursery.spawn(run_doh_query(resolver, "yaddnsc.test", domain::RecordKind::A, a_res));
            nursery.spawn(run_doh_query(resolver, "yaddnsc.test", domain::RecordKind::AAAA, aaaa_res));
            co_return;
        });
    }());

    ASSERT_TRUE(a_res.has_value()) << a_res.error().message;
    ASSERT_TRUE(aaaa_res.has_value()) << aaaa_res.error().message;
    auto parsed_a = dns::extract_address_answers(*a_res, "yaddnsc.test", domain::RecordKind::A);
    auto parsed_aaaa = dns::extract_address_answers(*aaaa_res, "yaddnsc.test", domain::RecordKind::AAAA);
    ASSERT_TRUE(parsed_a.has_value() && !parsed_a->empty());
    ASSERT_TRUE(parsed_aaaa.has_value() && !parsed_aaaa->empty());
    EXPECT_EQ(parsed_a->front().to_string(), "198.51.100.42");
    EXPECT_EQ(parsed_aaaa->front().to_string(), "2001:db8::42");
    EXPECT_EQ(server.accepted_connections(), 1);
    resolver.close();
}

}  // namespace
