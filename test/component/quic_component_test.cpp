//
// Component tests for generic OpenSslQuicConnection + OpenSslQuicStream over
// real loopback UDP using OpenSSL 3.5's QUIC server API.
//
// All ordering between client coroutines and the loopback server is established
// through protocol rendezvous streams and explicit entry notifications — never
// fixed sleeps or wall-clock timeout bets. The 120-second CTest watchdog bounds
// stalled runs externally.
//

#include <algorithm>
#include <array>
#include <atomic>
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
#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "coro/checkpoint.hpp"
#include "coro/loop.h"
#include "coro/notification.hpp"
#include "coro/run.hpp"
#include "coro/scope.hpp"
#include "coro/task.hpp"
#include "coro/with_nursery.hpp"
#include "domain/network/address_family.h"
#include "domain/network/inet_address.h"
#include "infrastructure/network/address/socket_addr.h"
#include "infrastructure/network/quic/connection.h"
#include "infrastructure/network/quic/context.h"
#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/tls/context.h"
#include "infrastructure/network/transport/options.h"
#include "infrastructure/network/transport/quic_connection.h"
#include "infrastructure/network/transport/quic_options.h"
#include "infrastructure/network/transport/quic_stream.h"
#include "infrastructure/network/transport/socket_ops.h"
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
    EXPECT_EQ(X509_set_version(out.cert.get(), 2), 1);
    EXPECT_EQ(ASN1_INTEGER_set(X509_get_serialNumber(out.cert.get()), 1), 1);
    EXPECT_NE(X509_gmtime_adj(X509_getm_notBefore(out.cert.get()), -60), nullptr);
    EXPECT_NE(X509_gmtime_adj(X509_getm_notAfter(out.cert.get()), 3600), nullptr);
    EXPECT_EQ(X509_set_pubkey(out.cert.get(), out.key.get()), 1);

    X509_NAME* name = X509_get_subject_name(out.cert.get());
    EXPECT_EQ(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("quic.test"),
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
    add_ext(NID_subject_alt_name, "DNS:quic.test,IP:127.0.0.1");

    EXPECT_GT(X509_sign(out.cert.get(), out.key.get(), EVP_sha256()), 0);

    out.pem_path =
        std::filesystem::temp_directory_path() / ("yaddnsc-quic-test-ca-" + std::to_string(::getpid()) + ".pem");
    const FilePtr file{std::fopen(out.pem_path.c_str(), "wb")};
    EXPECT_NE(file, nullptr);
    EXPECT_EQ(PEM_write_X509(file.get(), out.cert.get()), 1);
    return out;
}

int select_test_alpn(SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in,
                     const unsigned int inlen, void*) noexcept {
    static constexpr unsigned char TEST_ALPN[] = {9, 'q', 'u', 'i', 'c', '-', 't', 'e', 's', 't'};
    if (SSL_select_next_proto(const_cast<unsigned char**>(out), outlen, TEST_ALPN, sizeof(TEST_ALPN), in, inlen) ==
        OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

[[nodiscard]] std::string_view as_text(const std::span<const std::uint8_t> bytes) noexcept {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

[[nodiscard]] std::vector<std::uint8_t> to_bytes(const std::string_view text) {
    return {text.begin(), text.end()};
}

enum class ServerMode {
    ECHO,                   ///< Streaming echo on BIDI; records client UNI; answers "sync-uni" once UNI finishes.
    SERVER_PUSH_STREAMS,    ///< Pushes 1 UNI + 1 BIDI; answers "sync-push" once BIDI reply finishes.
    SERVER_PUSH_REJECTED,   ///< Pushes 1 BIDI; answers "sync-reject" once client rejection code is observed.
    RESET_PREFIX_STREAM,    ///< 'R' -> RESET_STREAM(0x1337); "sync-part" waits for "part"; "OK" waits for reset.
    REMOTE_FIN_FIRST,       ///< Immediately sends "fin-first"+FIN on non-sync BIDI; "sync-fin" waits for client write.
    CLOSE_CONN_ON_TRIGGER,  ///< 'S' stays silent; "sync-silent" waits for 'S'; 'C' sends CONNECTION_CLOSE(0x4242).
    HOLD_FOR_STREAM_LIMIT,  ///< Defers accepting streams until release_held_streams() is called.
    HOLD_STREAM_READ,       ///< Pauses reading stream 0 until release_held_reads() is called; otherwise echoes.
    RESET_MATRIX,           ///< Exercises peer UNI reset, client UNI STOP_SENDING, BIDI reset & half-reset, and close.
};

class LoopbackQuicServer {
public:
    LoopbackQuicServer(const EphemeralCert& cert, const ServerMode mode) : mode_(mode) {
        ctx_.reset(SSL_CTX_new(OSSL_QUIC_server_method()));
        EXPECT_NE(ctx_, nullptr);
        EXPECT_EQ(SSL_CTX_use_certificate(ctx_.get(), cert.cert.get()), 1);
        EXPECT_EQ(SSL_CTX_use_PrivateKey(ctx_.get(), cert.key.get()), 1);
        SSL_CTX_set_alpn_select_cb(ctx_.get(), &select_test_alpn, nullptr);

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

    LoopbackQuicServer(const LoopbackQuicServer&) = delete;
    LoopbackQuicServer& operator=(const LoopbackQuicServer&) = delete;
    LoopbackQuicServer(LoopbackQuicServer&&) = delete;
    LoopbackQuicServer& operator=(LoopbackQuicServer&&) = delete;

    ~LoopbackQuicServer() noexcept {
        thread_.request_stop();
        if (wake_write_) {
            const char byte = 1;
            [[maybe_unused]] const auto wrote = ::write(wake_write_.get(), &byte, 1);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        listener_.reset();
        ctx_.reset();
        fd_.reset();
        wake_read_.reset();
        wake_write_.reset();
    }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    [[nodiscard]] int connection_count() const noexcept { return connection_count_.load(std::memory_order_acquire); }

    [[nodiscard]] int uni_received_count() const noexcept { return uni_received_.load(std::memory_order_acquire); }

    [[nodiscard]] std::size_t uni_received_bytes() const noexcept {
        return uni_received_bytes_.load(std::memory_order_acquire);
    }

    [[nodiscard]] int client_reset_seen() const noexcept { return client_reset_seen_.load(std::memory_order_acquire); }

    [[nodiscard]] std::uint64_t last_client_reset_code() const noexcept {
        return last_client_reset_code_.load(std::memory_order_acquire);
    }

    [[nodiscard]] int push_bidi_reply_count() const noexcept {
        return push_bidi_replies_.load(std::memory_order_acquire);
    }

    [[nodiscard]] int remote_fin_first_received_count() const noexcept {
        return remote_fin_first_received_.load(std::memory_order_acquire);
    }

    [[nodiscard]] int push_rejected_count() const noexcept { return push_rejected_.load(std::memory_order_acquire); }

    [[nodiscard]] std::uint64_t push_reject_error_code() const noexcept {
        return push_reject_code_.load(std::memory_order_acquire);
    }

    [[nodiscard]] int half_reset_write_count() const noexcept {
        return half_reset_writes_.load(std::memory_order_acquire);
    }

    void release_held_streams() noexcept {
        release_held_.store(true, std::memory_order_release);
        if (wake_write_) {
            const char byte = 1;
            [[maybe_unused]] const auto wrote = ::write(wake_write_.get(), &byte, 1);
        }
    }

    void release_held_reads() noexcept {
        release_reads_.store(true, std::memory_order_release);
        if (wake_write_) {
            const char byte = 1;
            [[maybe_unused]] const auto wrote = ::write(wake_write_.get(), &byte, 1);
        }
    }

private:
    struct StreamState {
        SslPtr ssl;
        bool is_uni{false};
        bool is_server_push{false};
        bool read_done{false};
        bool write_done{false};
        bool concluded{false};
        bool remote_fin_sent{false};
        bool half_reset_sent{false};
        bool counted_part{false};
        bool counted_silent{false};
        std::vector<std::uint8_t> rx;
        std::vector<std::uint8_t> tx;
        std::size_t tx_offset{0};
    };

    struct ConnState {
        SslPtr conn;
        bool pushed{false};
        bool closing{false};
        int part_seen{0};
        int silent_seen{0};
        std::vector<StreamState> streams;
    };

    static void drain_tx(StreamState& s, SSL* conn) {
        while (s.tx_offset < s.tx.size()) {
            ERR_clear_error();
            std::size_t written = 0;
            const int ok = SSL_write_ex(s.ssl.get(), s.tx.data() + s.tx_offset, s.tx.size() - s.tx_offset, &written);
            if (ok == 1 && written > 0) {
                s.tx_offset += written;
                continue;
            }
            const int err = SSL_get_error(s.ssl.get(), ok);
            ERR_clear_error();
            if (err != SSL_ERROR_WANT_WRITE && err != SSL_ERROR_WANT_READ) {
                s.write_done = true;
            }
            break;
        }
        if (s.write_done && !s.concluded && s.tx_offset == s.tx.size()) {
            ERR_clear_error();
            if (SSL_stream_conclude(s.ssl.get(), 0) == 1) {
                s.concluded = true;
            } else {
                ERR_clear_error();
            }
        }
        SSL_handle_events(conn);
    }

    void run(const std::stop_token& stop) {
        std::vector<ConnState> conns;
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
            [[maybe_unused]] const int polled = ::poll(pfds.data(), pfds.size(), timeout_ms);
            if (stop.stop_requested()) {
                break;
            }
            if ((pfds[1].revents & POLLIN) != 0) {
                std::array<char, 16> drain_buf{};
                [[maybe_unused]] const auto drained = ::read(wake_read_.get(), drain_buf.data(), drain_buf.size());
            }

            SSL_handle_events(listener_.get());
            while (SSL* raw_conn = SSL_accept_connection(listener_.get(), SSL_ACCEPT_CONNECTION_NO_BLOCK)) {
                SslPtr conn{raw_conn};
                SSL_set_blocking_mode(conn.get(), 0);
                SSL_set_incoming_stream_policy(conn.get(), SSL_INCOMING_STREAM_POLICY_ACCEPT, 0);
                connection_count_.fetch_add(1, std::memory_order_release);
                ConnState cs;
                cs.conn = std::move(conn);
                conns.push_back(std::move(cs));
            }

            for (auto& active : conns) {
                SSL_handle_events(active.conn.get());

                if (!active.pushed && SSL_is_init_finished(active.conn.get()) == 1 &&
                    (mode_ == ServerMode::SERVER_PUSH_STREAMS || mode_ == ServerMode::SERVER_PUSH_REJECTED ||
                     mode_ == ServerMode::RESET_MATRIX)) {
                    active.pushed = true;
                    if (mode_ == ServerMode::SERVER_PUSH_STREAMS) {
                        if (SSL* raw_uni = SSL_new_stream(active.conn.get(), SSL_STREAM_FLAG_UNI)) {
                            StreamState st;
                            st.ssl = SslPtr{raw_uni};
                            st.is_uni = true;
                            st.is_server_push = true;
                            st.read_done = true;
                            st.write_done = true;
                            st.tx = to_bytes("server-uni-hello");
                            drain_tx(st, active.conn.get());
                            active.streams.push_back(std::move(st));
                        }
                        if (SSL* raw_bidi = SSL_new_stream(active.conn.get(), 0)) {
                            StreamState st;
                            st.ssl = SslPtr{raw_bidi};
                            st.is_uni = false;
                            st.is_server_push = true;
                            st.write_done = true;
                            st.tx = to_bytes("server-bidi-ping");
                            drain_tx(st, active.conn.get());
                            active.streams.push_back(std::move(st));
                        }
                    } else if (mode_ == ServerMode::RESET_MATRIX) {
                        if (SSL* raw_uni = SSL_new_stream(active.conn.get(), SSL_STREAM_FLAG_UNI)) {
                            const SslPtr uni{raw_uni};
                            const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = 0x2468U};
                            [[maybe_unused]] const int reset_ok =
                                SSL_stream_reset(uni.get(), &reset_args, sizeof(reset_args));
                            SSL_handle_events(active.conn.get());
                        }
                    } else {
                        if (SSL* raw_bidi = SSL_new_stream(active.conn.get(), SSL_STREAM_FLAG_NO_BLOCK)) {
                            StreamState st;
                            st.ssl = SslPtr{raw_bidi};
                            st.is_uni = false;
                            st.is_server_push = true;
                            st.write_done = false;
                            st.tx = to_bytes("rejected-push");
                            drain_tx(st, active.conn.get());
                            active.streams.push_back(std::move(st));
                        } else {
                            ERR_clear_error();
                        }
                    }
                }

                const bool should_accept =
                    mode_ != ServerMode::HOLD_FOR_STREAM_LIMIT || release_held_.load(std::memory_order_acquire);
                while (should_accept) {
                    SSL* raw_stream = SSL_accept_stream(active.conn.get(), SSL_ACCEPT_STREAM_NO_BLOCK);
                    if (raw_stream == nullptr) {
                        break;
                    }
                    const int stype = SSL_get_stream_type(raw_stream);
                    StreamState st;
                    st.ssl = SslPtr{raw_stream};
                    st.is_uni = (stype != SSL_STREAM_TYPE_BIDI);
                    active.streams.push_back(std::move(st));
                }

                bool close_conn = false;
                for (auto it = active.streams.begin(); it != active.streams.end();) {
                    if (it->is_server_push && mode_ == ServerMode::SERVER_PUSH_REJECTED) {
                        std::array<std::uint8_t, 16> tmp{};
                        std::size_t n = 0;
                        ERR_clear_error();
                        [[maybe_unused]] const int probe_ok = SSL_read_ex(it->ssl.get(), tmp.data(), tmp.size(), &n);
                        ERR_clear_error();
                        const int wstate = SSL_get_stream_write_state(it->ssl.get());
                        const int rstate = SSL_get_stream_read_state(it->ssl.get());
                        if (wstate == SSL_STREAM_STATE_RESET_REMOTE || rstate == SSL_STREAM_STATE_RESET_REMOTE) {
                            std::uint64_t code = 0;
                            if (wstate == SSL_STREAM_STATE_RESET_REMOTE) {
                                [[maybe_unused]] const int got = SSL_get_stream_write_error_code(it->ssl.get(), &code);
                            } else {
                                [[maybe_unused]] const int got = SSL_get_stream_read_error_code(it->ssl.get(), &code);
                            }
                            push_reject_code_.store(code, std::memory_order_release);
                            push_rejected_.fetch_add(1, std::memory_order_release);
                            it = active.streams.erase(it);
                            continue;
                        }
                        drain_tx(*it, active.conn.get());
                        ++it;
                        continue;
                    }

                    const bool pause_read = mode_ == ServerMode::HOLD_STREAM_READ &&
                                            SSL_get_stream_id(it->ssl.get()) == 0U &&
                                            !release_reads_.load(std::memory_order_acquire);
                    if (!it->read_done && !pause_read) {
                        std::array<std::uint8_t, 4096> buf{};
                        std::size_t n = 0;
                        int last_ok = 0;
                        for (;;) {
                            ERR_clear_error();
                            last_ok = SSL_read_ex(it->ssl.get(), buf.data(), buf.size(), &n);
                            if (last_ok == 1 && n > 0) {
                                it->rx.insert(it->rx.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
                                // Stream echo immediately for large full-duplex transfers once we know
                                // this isn't a control "sync-uni" stream.
                                if ((mode_ == ServerMode::ECHO || mode_ == ServerMode::HOLD_STREAM_READ) &&
                                    !it->is_uni && it->rx.size() > 8U) {
                                    if (it->tx.empty()) {
                                        it->tx = it->rx;
                                    } else {
                                        it->tx.insert(it->tx.end(), buf.begin(),
                                                      buf.begin() + static_cast<std::ptrdiff_t>(n));
                                    }
                                    drain_tx(*it, active.conn.get());
                                }
                                continue;
                            }
                            break;
                        }
                        const int ssl_err = SSL_get_error(it->ssl.get(), last_ok);
                        if (ssl_err == SSL_ERROR_ZERO_RETURN) {
                            it->read_done = true;
                        } else if (ssl_err != SSL_ERROR_WANT_READ && ssl_err != SSL_ERROR_WANT_WRITE) {
                            if (SSL_get_stream_read_state(it->ssl.get()) == SSL_STREAM_STATE_RESET_REMOTE) {
                                std::uint64_t code = 0;
                                [[maybe_unused]] const int got = SSL_get_stream_read_error_code(it->ssl.get(), &code);
                                last_client_reset_code_.store(code, std::memory_order_release);
                                client_reset_seen_.fetch_add(1, std::memory_order_release);
                            }
                            ERR_clear_error();
                            it = active.streams.erase(it);
                            continue;
                        }
                        ERR_clear_error();
                    }

                    if (it->is_uni && !it->is_server_push) {
                        if (mode_ == ServerMode::RESET_MATRIX && !it->rx.empty() && it->rx[0] == 'U') {
                            uni_aborted_.fetch_add(1, std::memory_order_release);
                            it = active.streams.erase(it);
                            SSL_handle_events(active.conn.get());
                            continue;
                        }
                        if (it->read_done) {
                            uni_received_bytes_.fetch_add(it->rx.size(), std::memory_order_release);
                            uni_received_.fetch_add(1, std::memory_order_release);
                            it = active.streams.erase(it);
                            continue;
                        }
                        ++it;
                        continue;
                    }

                    if (it->is_server_push) {
                        drain_tx(*it, active.conn.get());
                        if (it->is_uni && it->concluded) {
                            it = active.streams.erase(it);
                            continue;
                        }
                        if (!it->is_uni && it->read_done && it->concluded) {
                            if (as_text(it->rx) == "client-bidi-pong") {
                                push_bidi_replies_.fetch_add(1, std::memory_order_release);
                            }
                            it = active.streams.erase(it);
                            continue;
                        }
                        ++it;
                        continue;
                    }

                    const std::string_view req_text = as_text(it->rx);

                    if (mode_ == ServerMode::ECHO || mode_ == ServerMode::HOLD_STREAM_READ) {
                        if (it->read_done) {
                            if (req_text == "sync-uni" && uni_received_.load(std::memory_order_acquire) == 0) {
                                ++it;
                                continue;
                            }
                            if (req_text == "sync-reset" && client_reset_seen_.load(std::memory_order_acquire) == 0) {
                                ++it;
                                continue;
                            }
                            if (it->tx.empty()) {
                                it->tx = it->rx;
                            }
                            it->write_done = true;
                        }
                        drain_tx(*it, active.conn.get());
                        if (it->read_done && it->concluded) {
                            it = active.streams.erase(it);
                            continue;
                        }
                        ++it;
                        continue;
                    }

                    if (mode_ == ServerMode::SERVER_PUSH_STREAMS) {
                        if (it->read_done && req_text == "sync-push") {
                            if (push_bidi_replies_.load(std::memory_order_acquire) == 0) {
                                ++it;
                                continue;
                            }
                            if (it->tx.empty()) {
                                it->tx = it->rx;
                            }
                            it->write_done = true;
                            drain_tx(*it, active.conn.get());
                            if (it->concluded) {
                                it = active.streams.erase(it);
                                continue;
                            }
                        }
                        ++it;
                        continue;
                    }

                    if (mode_ == ServerMode::SERVER_PUSH_REJECTED) {
                        if (it->read_done && req_text == "sync-reject") {
                            if (push_rejected_.load(std::memory_order_acquire) == 0) {
                                ++it;
                                continue;
                            }
                            if (it->tx.empty()) {
                                it->tx = it->rx;
                            }
                            it->write_done = true;
                            drain_tx(*it, active.conn.get());
                            if (it->concluded) {
                                it = active.streams.erase(it);
                                continue;
                            }
                        }
                        ++it;
                        continue;
                    }

                    if (mode_ == ServerMode::HOLD_FOR_STREAM_LIMIT) {
                        if (it->read_done) {
                            if (it->tx.empty()) {
                                it->tx = it->rx;
                            }
                            it->write_done = true;
                        }
                        drain_tx(*it, active.conn.get());
                        if (it->read_done && it->concluded) {
                            it = active.streams.erase(it);
                            continue;
                        }
                        ++it;
                        continue;
                    }

                    if (mode_ == ServerMode::RESET_PREFIX_STREAM) {
                        if (!it->rx.empty() && it->rx[0] == 'R') {
                            const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = 0x1337U};
                            [[maybe_unused]] const int reset_ok =
                                SSL_stream_reset(it->ssl.get(), &reset_args, sizeof(reset_args));
                            SSL_handle_events(active.conn.get());
                            it = active.streams.erase(it);
                            continue;
                        }
                        if (!it->counted_part && req_text == "part") {
                            it->counted_part = true;
                            ++active.part_seen;
                        }
                        if (it->read_done) {
                            if (req_text == "sync-part" && active.part_seen == 0) {
                                ++it;
                                continue;
                            }
                            if (req_text == "OK" && client_reset_seen_.load(std::memory_order_acquire) == 0) {
                                ++it;
                                continue;
                            }
                            if (it->tx.empty()) {
                                it->tx = it->rx;
                            }
                            it->write_done = true;
                            drain_tx(*it, active.conn.get());
                            if (it->concluded) {
                                it = active.streams.erase(it);
                                continue;
                            }
                        }
                        ++it;
                        continue;
                    }

                    if (mode_ == ServerMode::REMOTE_FIN_FIRST) {
                        if (it->read_done && req_text == "sync-fin") {
                            if (remote_fin_first_received_.load(std::memory_order_acquire) == 0) {
                                ++it;
                                continue;
                            }
                            if (it->tx.empty()) {
                                it->tx = it->rx;
                            }
                            it->write_done = true;
                            drain_tx(*it, active.conn.get());
                            if (it->concluded) {
                                it = active.streams.erase(it);
                                continue;
                            }
                            ++it;
                            continue;
                        }
                        if (!it->remote_fin_sent && !it->rx.empty() && req_text.starts_with("after-")) {
                            it->remote_fin_sent = true;
                            it->tx = to_bytes("fin-first");
                            it->write_done = true;
                        }
                        drain_tx(*it, active.conn.get());
                        if (it->read_done && it->concluded) {
                            if (req_text == "after-remote-fin") {
                                remote_fin_first_received_.fetch_add(1, std::memory_order_release);
                            }
                            it = active.streams.erase(it);
                            continue;
                        }
                        ++it;
                        continue;
                    }

                    if (mode_ == ServerMode::CLOSE_CONN_ON_TRIGGER) {
                        if (!it->counted_silent && req_text == "S") {
                            it->counted_silent = true;
                            ++active.silent_seen;
                        }
                        if (it->read_done && req_text == "sync-silent") {
                            if (active.silent_seen == 0) {
                                ++it;
                                continue;
                            }
                            if (it->tx.empty()) {
                                it->tx = it->rx;
                            }
                            it->write_done = true;
                            drain_tx(*it, active.conn.get());
                            if (it->concluded) {
                                it = active.streams.erase(it);
                                continue;
                            }
                            ++it;
                            continue;
                        }
                        if (!it->rx.empty() && it->rx[0] == 'C') {
                            close_conn = true;
                            break;
                        }
                        ++it;
                        continue;
                    }

                    if (mode_ == ServerMode::RESET_MATRIX) {
                        if (!it->rx.empty() && it->rx[0] == 'R') {
                            const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = 0x1337U};
                            [[maybe_unused]] const int reset_ok =
                                SSL_stream_reset(it->ssl.get(), &reset_args, sizeof(reset_args));
                            SSL_handle_events(active.conn.get());
                            it = active.streams.erase(it);
                            continue;
                        }
                        if (!it->rx.empty() && it->rx[0] == 'H') {
                            if (!it->half_reset_sent) {
                                it->half_reset_sent = true;
                                const SSL_STREAM_RESET_ARGS reset_args{.quic_error_code = 0x1337U};
                                [[maybe_unused]] const int reset_ok =
                                    SSL_stream_reset(it->ssl.get(), &reset_args, sizeof(reset_args));
                                SSL_handle_events(active.conn.get());
                            }
                            if (it->read_done) {
                                if (req_text == "H-tail") {
                                    half_reset_writes_.fetch_add(1, std::memory_order_release);
                                }
                                it = active.streams.erase(it);
                                continue;
                            }
                            ++it;
                            continue;
                        }
                        if (!it->rx.empty() && it->rx[0] == 'C') {
                            close_conn = true;
                            break;
                        }
                        if (it->read_done) {
                            if (req_text == "sync-uni-abort" && uni_aborted_.load(std::memory_order_acquire) == 0) {
                                ++it;
                                continue;
                            }
                            if (req_text == "sync-half-reset" &&
                                half_reset_writes_.load(std::memory_order_acquire) == 0) {
                                ++it;
                                continue;
                            }
                            if (it->tx.empty()) {
                                it->tx = it->rx;
                            }
                            it->write_done = true;
                            drain_tx(*it, active.conn.get());
                            if (it->concluded) {
                                it = active.streams.erase(it);
                                continue;
                            }
                        }
                        ++it;
                        continue;
                    }

                    ++it;
                }

                if (close_conn || active.closing) {
                    // Close the connection without waiting to flush stream data
                    // before tearing down stream objects so OpenSSL emits
                    // CONNECTION_CLOSE immediately instead of preceding it with
                    // per-stream RESET_STREAM / STOP_SENDING frames.
                    active.closing = true;
                    const SSL_SHUTDOWN_EX_ARGS shutdown_args{.quic_error_code = 0x4242U, .quic_reason = nullptr};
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

    ServerMode mode_;
    support::UniqueFd fd_;
    support::UniqueFd wake_read_;
    support::UniqueFd wake_write_;
    std::uint16_t port_{0};
    SslCtxPtr ctx_;
    SslPtr listener_;
    std::atomic<int> connection_count_{0};
    std::atomic<int> uni_received_{0};
    std::atomic<std::size_t> uni_received_bytes_{0};
    std::atomic<int> client_reset_seen_{0};
    std::atomic<std::uint64_t> last_client_reset_code_{0};
    std::atomic<int> push_bidi_replies_{0};
    std::atomic<int> remote_fin_first_received_{0};
    std::atomic<int> push_rejected_{0};
    std::atomic<std::uint64_t> push_reject_code_{0};
    std::atomic<int> uni_aborted_{0};
    std::atomic<int> half_reset_writes_{0};
    std::atomic<bool> release_held_{false};
    std::atomic<bool> release_reads_{false};
    std::jthread thread_;
};

class CancelScopeSlotGuard {
public:
    explicit CancelScopeSlotGuard(coro::CancelScope*& slot) noexcept : slot_(slot) {}

    ~CancelScopeSlotGuard() noexcept { slot_ = nullptr; }

    CancelScopeSlotGuard(const CancelScopeSlotGuard&) = delete;
    CancelScopeSlotGuard& operator=(const CancelScopeSlotGuard&) = delete;
    CancelScopeSlotGuard(CancelScopeSlotGuard&&) = delete;
    CancelScopeSlotGuard& operator=(CancelScopeSlotGuard&&) = delete;

private:
    coro::CancelScope*& slot_;
};

[[nodiscard]] std::shared_ptr<const net::QuicContext> make_quic_context(const EphemeralCert& cert) {
    auto tls_ctx =
        net::TlsContext::create(net::TlsTrustOptions{.verify_peer = true, .ca_bundle = cert.pem_path.string()});
    EXPECT_TRUE(tls_ctx.has_value());
    auto quic_ctx = net::QuicContext::create_from(**tls_ctx);
    EXPECT_TRUE(quic_ctx.has_value());
    return *quic_ctx;
}

[[nodiscard]] net::TlsOptions make_test_tls_options() {
    net::TlsOptions opts;
    opts.sni_hostname = "quic.test";
    opts.alpn_proto = {9, 'q', 'u', 'i', 'c', '-', 't', 'e', 's', 't'};
    return opts;
}

/// Assert that a stream operation observes peer CONNECTION_CLOSE with
/// @p expected_app_error, without assuming frame arrival order if a peer emits
/// RESET_STREAM ahead of CONNECTION_CLOSE.
[[nodiscard]] coro::Task<void> expect_peer_close_observed(net::OpenSslQuicConnection& conn,
                                                          const std::expected<std::size_t, net::QuicStreamError>& res,
                                                          const std::uint64_t expected_app_error) {
    EXPECT_FALSE(res.has_value());
    if (res) {
        co_return;
    }
    if (res.error().code() == net::QuicStreamErrorCode::STREAM_RESET) {
        auto probe = co_await conn.open_stream(net::QuicStreamType::BIDI);
        if (probe) {
            std::array<std::uint8_t, 16> probe_buf{};
            const auto probe_res = co_await (*probe)->read_some(probe_buf);
            EXPECT_FALSE(probe_res.has_value());
            if (!probe_res) {
                EXPECT_EQ(probe_res.error().code(), net::QuicStreamErrorCode::CONNECTION_FAILED);
                EXPECT_EQ(probe_res.error().app_error_code(), expected_app_error);
            }
            (*probe)->close();
        } else {
            EXPECT_EQ(probe.error().code(), net::QuicStreamErrorCode::CONNECTION_FAILED);
            EXPECT_EQ(probe.error().app_error_code(), expected_app_error);
        }
        co_return;
    }
    EXPECT_EQ(res.error().code(), net::QuicStreamErrorCode::CONNECTION_FAILED);
    EXPECT_EQ(res.error().app_error_code(), expected_app_error);
}

TEST(QuicConnectionComponentTest, BidiStream_EchoAndSequentialReuse_PreservesAlpn) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::ECHO);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_FALSE(conn.connected());
        EXPECT_TRUE(conn.selected_alpn().empty());
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }
        EXPECT_TRUE(conn.connected());
        EXPECT_EQ(conn.selected_alpn(), "quic-test");

        // Stream 1: chunked send + finish + read_exact + EOF.
        {
            auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(opened.has_value());
            if (!opened) {
                co_return;
            }
            auto& s = **opened;
            EXPECT_EQ(s.type(), net::QuicStreamType::BIDI);
            EXPECT_EQ(s.state(), net::QuicStreamState::OPEN);

            const auto part1 = to_bytes("hello-");
            const auto part2 = to_bytes("quic-stream");
            EXPECT_TRUE((co_await s.send_all(part1)).has_value());
            EXPECT_TRUE((co_await s.send_all(part2)).has_value());
            EXPECT_TRUE((co_await s.finish()).has_value());
            EXPECT_EQ(s.state(), net::QuicStreamState::HALF_CLOSED_LOCAL);

            std::string received(part1.size() + part2.size(), '\0');
            EXPECT_TRUE((co_await s.read_exact(std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(received.data()),
                                                                       received.size())))
                            .has_value());
            EXPECT_EQ(received, "hello-quic-stream");

            std::array<std::uint8_t, 8> eof_buf{};
            const auto eof = co_await s.read_some(eof_buf);
            EXPECT_FALSE(eof.has_value());
            if (!eof) {
                EXPECT_EQ(eof.error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
            }
            EXPECT_EQ(s.state(), net::QuicStreamState::CLOSED);
        }

        // Stream 2 sequentially reuses the established connection.
        {
            const auto req = to_bytes("ping");
            const auto resp = co_await conn.exchange_stream(req, 64);
            EXPECT_TRUE(resp.has_value());
            if (resp) {
                EXPECT_EQ(*resp, req);
            }
        }
        conn.close();
    }());

    EXPECT_EQ(server.connection_count(), 1);
}

TEST(QuicConnectionComponentTest, UniStream_LocalWriteOnly_EnforcesDirectionAndDeliversPayload) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::ECHO);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }
        auto opened = co_await conn.open_stream(net::QuicStreamType::UNI);
        EXPECT_TRUE(opened.has_value());
        if (!opened) {
            co_return;
        }
        auto& uni = **opened;
        EXPECT_EQ(uni.type(), net::QuicStreamType::UNI);
        EXPECT_EQ(uni.state(), net::QuicStreamState::OPEN);

        // Local UNI is write-only: read_some must fail with INVALID_STATE.
        std::array<std::uint8_t, 8> buf{};
        const auto bad_read = co_await uni.read_some(buf);
        EXPECT_FALSE(bad_read.has_value());
        if (!bad_read) {
            EXPECT_EQ(bad_read.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
        }

        const std::vector<std::uint8_t> payload(256U, std::uint8_t{0x5A});
        EXPECT_TRUE((co_await uni.send_all(payload)).has_value());
        EXPECT_TRUE((co_await uni.finish()).has_value());
        EXPECT_EQ(uni.state(), net::QuicStreamState::CLOSED);

        // Server answers "sync-uni" only after the UNI stream has been read to FIN.
        const auto sync = to_bytes("sync-uni");
        const auto ack = co_await conn.exchange_stream(sync, 64);
        EXPECT_TRUE(ack.has_value());
        conn.close();
    }());

    EXPECT_EQ(server.uni_received_count(), 1);
    EXPECT_EQ(server.uni_received_bytes(), 256U);
}

TEST(QuicConnectionComponentTest, AcceptStream_PolicyAccept_ReceivesServerUniAndBidiStreams) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::SERVER_PUSH_STREAMS);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::QuicOptions qopts;
    qopts.incoming_streams = net::QuicIncomingStreamPolicy::ACCEPT;
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options(), qopts);

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }

        bool saw_uni = false;
        bool saw_bidi = false;
        for (int i = 0; i < 2; ++i) {
            auto accepted = co_await conn.accept_stream();
            EXPECT_TRUE(accepted.has_value());
            if (!accepted) {
                co_return;
            }
            auto& s = **accepted;

            if (s.type() == net::QuicStreamType::UNI) {
                saw_uni = true;
                const std::array<std::uint8_t, 1> one{1};
                EXPECT_EQ((co_await s.send_some(one)).error().code(), net::QuicStreamErrorCode::INVALID_STATE);
                EXPECT_EQ((co_await s.finish()).error().code(), net::QuicStreamErrorCode::INVALID_STATE);

                std::string body(16U, '\0');
                EXPECT_TRUE((co_await s.read_exact(
                                 std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(body.data()), body.size())))
                                .has_value());
                EXPECT_EQ(body, "server-uni-hello");
                std::array<std::uint8_t, 4> eof_buf{};
                EXPECT_EQ((co_await s.read_some(eof_buf)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
                EXPECT_EQ(s.state(), net::QuicStreamState::CLOSED);
            } else {
                saw_bidi = true;
                std::string body(16U, '\0');
                EXPECT_TRUE((co_await s.read_exact(
                                 std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(body.data()), body.size())))
                                .has_value());
                EXPECT_EQ(body, "server-bidi-ping");
                std::array<std::uint8_t, 4> eof_buf{};
                EXPECT_EQ((co_await s.read_some(eof_buf)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
                EXPECT_EQ(s.state(), net::QuicStreamState::HALF_CLOSED_REMOTE);

                const auto pong = to_bytes("client-bidi-pong");
                EXPECT_TRUE((co_await s.send_all(pong)).has_value());
                EXPECT_TRUE((co_await s.finish()).has_value());
                EXPECT_EQ(s.state(), net::QuicStreamState::CLOSED);
            }
        }
        EXPECT_TRUE(saw_uni);
        EXPECT_TRUE(saw_bidi);

        // Server answers "sync-push" only after receiving client's BIDI reply to FIN.
        const auto sync = to_bytes("sync-push");
        const auto ack = co_await conn.exchange_stream(sync, 64);
        EXPECT_TRUE(ack.has_value());
        conn.close();
    }());

    EXPECT_EQ(server.push_bidi_reply_count(), 1);
}

TEST(QuicConnectionComponentTest, AcceptStream_PolicyReject_RejectsServerPushWithConfiguredCode) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::SERVER_PUSH_REJECTED);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::QuicOptions qopts;
    qopts.incoming_streams = net::QuicIncomingStreamPolicy::REJECT;
    qopts.incoming_stream_reject_code = 0x77U;
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options(), qopts);

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }
        const auto accepted = co_await conn.accept_stream();
        EXPECT_FALSE(accepted.has_value());
        if (!accepted) {
            EXPECT_EQ(accepted.error().code(), net::QuicStreamErrorCode::INCOMING_STREAMS_DISABLED);
        }

        // Server answers "sync-reject" only after observing the client's rejection code on the pushed stream.
        const auto sync = to_bytes("sync-reject");
        const auto ack = co_await conn.exchange_stream(sync, 64);
        EXPECT_TRUE(ack.has_value());
        conn.close();
    }());

    EXPECT_EQ(server.push_rejected_count(), 1);
    EXPECT_EQ(server.push_reject_error_code(), 0x77U);
}

TEST(QuicConnectionComponentTest, Streams_ConcurrentAndLargePayload_MultiplexWithFlowControl) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::ECHO);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }

        // 1. 8 concurrent BIDI streams.
        constexpr std::size_t STREAM_COUNT = 8;
        std::array<bool, STREAM_COUNT> ok{};
        auto run_echo = [](net::OpenSslQuicConnection& c, std::size_t idx, bool& passed) -> coro::Task<void> {
            std::vector<std::uint8_t> payload(1024U, static_cast<std::uint8_t>(idx + 1U));
            const auto resp = co_await c.exchange_stream(payload, payload.size());
            passed = resp.has_value() && *resp == payload;
        };
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            for (std::size_t i = 0; i < STREAM_COUNT; ++i) {
                group.spawn(run_echo(conn, i, ok[i]));
            }
            co_return;
        });
        for (const bool passed : ok) {
            EXPECT_TRUE(passed);
        }

        // 2. Large 512 KiB full-duplex streaming (concurrent reader & writer on one BIDI stream).
        constexpr std::size_t LARGE_BYTES = 512U * 1024U;
        std::vector<std::uint8_t> tx_data(LARGE_BYTES);
        for (std::size_t i = 0; i < LARGE_BYTES; ++i) {
            tx_data[i] = static_cast<std::uint8_t>((i * 31U + 17U) & 0xFFU);
        }

        auto large_exp = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(large_exp.has_value());
        if (!large_exp) {
            co_return;
        }
        auto& large = **large_exp;

        std::vector<std::uint8_t> rx_data(LARGE_BYTES);
        std::expected<void, net::QuicStreamError> write_res;
        std::expected<void, net::QuicStreamError> fin_res;
        std::expected<void, net::QuicStreamError> read_res;

        auto run_write_and_fin = [](net::QuicStream& st, std::span<const std::uint8_t> data,
                                    std::expected<void, net::QuicStreamError>& w_res,
                                    std::expected<void, net::QuicStreamError>& f_res) -> coro::Task<void> {
            w_res = co_await st.send_all(data);
            if (w_res) {
                f_res = co_await st.finish();
            }
        };
        auto run_read_exact = [](net::QuicStream& st, std::span<std::uint8_t> out,
                                 std::expected<void, net::QuicStreamError>& r_res) -> coro::Task<void> {
            r_res = co_await st.read_exact(out);
        };

        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_write_and_fin(large, tx_data, write_res, fin_res));
            group.spawn(run_read_exact(large, rx_data, read_res));
            co_return;
        });

        EXPECT_TRUE(write_res.has_value());
        EXPECT_TRUE(fin_res.has_value());
        EXPECT_TRUE(read_res.has_value());
        EXPECT_EQ(rx_data, tx_data);

        std::array<std::uint8_t, 8> eof_buf{};
        EXPECT_EQ((co_await large.read_some(eof_buf)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
        EXPECT_EQ(large.state(), net::QuicStreamState::CLOSED);
        conn.close();
    }());

    EXPECT_EQ(server.connection_count(), 1);
}

TEST(QuicConnectionComponentTest, BidiStream_RemoteFinFirst_AllowsContinuedLocalWrite) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::REMOTE_FIN_FIRST);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }
        auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(opened.has_value());
        if (!opened) {
            co_return;
        }
        auto& s = **opened;

        // Write initial bytes so the peer learns about the stream, then read peer's immediate FIN.
        const auto part1 = to_bytes("after-");
        EXPECT_TRUE((co_await s.send_all(part1)).has_value());

        std::string greeting(9U, '\0');
        EXPECT_TRUE((co_await s.read_exact(
                         std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(greeting.data()), greeting.size())))
                        .has_value());
        EXPECT_EQ(greeting, "fin-first");

        std::array<std::uint8_t, 8> eof_buf{};
        EXPECT_EQ((co_await s.read_some(eof_buf)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
        EXPECT_EQ(s.state(), net::QuicStreamState::HALF_CLOSED_REMOTE);

        // Write half must still work after peer FIN.
        const auto part2 = to_bytes("remote-fin");
        EXPECT_TRUE((co_await s.send_all(part2)).has_value());
        EXPECT_TRUE((co_await s.finish()).has_value());
        EXPECT_EQ(s.state(), net::QuicStreamState::CLOSED);

        // Server answers "sync-fin" only after reading client's post-remote-FIN write to EOF.
        const auto sync = to_bytes("sync-fin");
        const auto ack = co_await conn.exchange_stream(sync, 64);
        EXPECT_TRUE(ack.has_value());
        conn.close();
    }());

    EXPECT_EQ(server.remote_fin_first_received_count(), 1);
}

TEST(QuicConnectionComponentTest, StreamReset_PeerAndLocal_PreserveAppErrorCodeAndSibling) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::RESET_PREFIX_STREAM);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }

        // 1. Peer RESET_STREAM(0x1337) is isolated to that stream.
        {
            auto s = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(s.has_value());
            if (!s) {
                co_return;
            }
            const std::uint64_t sid = (*s)->id();
            const std::array<std::uint8_t, 1> trigger{'R'};
            EXPECT_TRUE((co_await (*s)->send_all(trigger)).has_value());
            EXPECT_TRUE((co_await (*s)->finish()).has_value());

            std::array<std::uint8_t, 16> buf{};
            const auto r = co_await (*s)->read_some(buf);
            EXPECT_FALSE(r.has_value());
            if (!r) {
                EXPECT_EQ(r.error().code(), net::QuicStreamErrorCode::STREAM_RESET);
                EXPECT_EQ(r.error().app_error_code(), 0x1337U);
                EXPECT_EQ(r.error().stream_id(), sid);
            }
            EXPECT_EQ((*s)->state(), net::QuicStreamState::RESET);
        }

        // 2. Local reset(0x42) delivers error code to server while waking a parked reader.
        {
            auto s = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(s.has_value());
            if (!s) {
                co_return;
            }
            const auto partial = to_bytes("part");
            EXPECT_TRUE((co_await (*s)->send_all(partial)).has_value());

            std::array<std::uint8_t, 16> buf{};
            std::expected<std::size_t, net::QuicStreamError> pending_read;
            std::expected<void, net::QuicStreamError> reset_res;
            coro::Notification reader_entering;

            auto run_read = [](net::QuicStream& st, std::span<std::uint8_t> b, coro::Notification& entered,
                               std::expected<std::size_t, net::QuicStreamError>& out) -> coro::Task<void> {
                entered.notify();
                out = co_await st.read_some(b);
            };
            auto run_reset = [](net::OpenSslQuicConnection& c, net::QuicStream& st, coro::Notification& entered,
                                std::expected<void, net::QuicStreamError>& out) -> coro::Task<void> {
                co_await entered.wait();
                // Wait for server to observe "part" via a sibling round-trip; by the time this
                // returns, the reader coroutine has already entered read_some() and parked in IoPump.
                const auto sync = to_bytes("sync-part");
                EXPECT_TRUE((co_await c.exchange_stream(sync, 64)).has_value());
                out = co_await st.reset(0x42U);
            };
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_read(**s, buf, reader_entering, pending_read));
                group.spawn(run_reset(conn, **s, reader_entering, reset_res));
                co_return;
            });

            EXPECT_TRUE(reset_res.has_value());
            EXPECT_FALSE(pending_read.has_value());
            if (!pending_read) {
                EXPECT_EQ(pending_read.error().code(), net::QuicStreamErrorCode::STREAM_RESET);
                EXPECT_EQ(pending_read.error().app_error_code(), 0x42U);
            }
            EXPECT_EQ((*s)->state(), net::QuicStreamState::RESET);
        }

        // 3. Server answers "OK" only after observing client's RESET_STREAM(0x42), proving
        //    both reset delivery and continued connection health.
        const auto ok_msg = to_bytes("OK");
        const auto echoed = co_await conn.exchange_stream(ok_msg, 16);
        EXPECT_TRUE(echoed.has_value());
        if (echoed) {
            EXPECT_EQ(*echoed, ok_msg);
        }
        conn.close();
    }());

    EXPECT_EQ(server.connection_count(), 1);
    EXPECT_GE(server.client_reset_seen(), 1);
    EXPECT_EQ(server.last_client_reset_code(), 0x42U);
}

TEST(QuicConnectionComponentTest, OpenStream_PeerStreamLimit_WaitsAndResumesOnCredit) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::HOLD_FOR_STREAM_LIMIT);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }

        // Exhaust the peer's exact initial MAX_STREAMS(BIDI) budget deterministically.
        const auto initial_avail = conn.available_streams(net::QuicStreamType::BIDI);
        EXPECT_TRUE(initial_avail.has_value());
        if (!initial_avail || *initial_avail == 0) {
            co_return;
        }

        std::vector<std::unique_ptr<net::QuicStream>> held;
        held.reserve(static_cast<std::size_t>(*initial_avail));
        const std::array<std::uint8_t, 1> byte{'x'};
        while (conn.available_streams(net::QuicStreamType::BIDI).value_or(0) > 0) {
            auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(opened.has_value());
            if (!opened) {
                co_return;
            }
            EXPECT_TRUE((co_await (*opened)->send_all(byte)).has_value());
            EXPECT_TRUE((co_await (*opened)->finish()).has_value());
            held.push_back(std::move(*opened));
        }
        EXPECT_EQ(conn.available_streams(net::QuicStreamType::BIDI), 0U);

        // Start a waiting open_stream() at limit, verify it parks, then release held streams
        // on the server so the peer grants fresh MAX_STREAMS credit.
        std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError> next_stream;
        bool open_completed = false;
        coro::Notification open_entering;

        auto wait_open =
            [](net::OpenSslQuicConnection& c, coro::Notification& entering, bool& completed,
               std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>& out) -> coro::Task<void> {
            entering.notify();
            out = co_await c.open_stream(net::QuicStreamType::BIDI);
            completed = true;
        };
        auto release_server = [](LoopbackQuicServer& srv, coro::Notification& entering, const bool& completed,
                                 std::vector<std::unique_ptr<net::QuicStream>>& streams) -> coro::Task<void> {
            co_await entering.wait();
            // Yield past open_stream()'s entry checkpoints so it hits STREAM_COUNT_LIMITED
            // and parks in IoPump before releasing credit.
            co_await coro::checkpoint();
            co_await coro::checkpoint();
            EXPECT_FALSE(completed);

            srv.release_held_streams();
            const std::size_t to_drain = std::min<std::size_t>(streams.size(), 16U);
            for (std::size_t i = 0; i < to_drain; ++i) {
                std::array<std::uint8_t, 8> sink{};
                while ((co_await streams[i]->read_some(sink)).has_value()) {
                }
                streams[i]->close();
            }
        };
        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(wait_open(conn, open_entering, open_completed, next_stream));
            group.spawn(release_server(server, open_entering, open_completed, held));
            co_return;
        });

        EXPECT_TRUE(open_completed);
        EXPECT_TRUE(next_stream.has_value());
        if (next_stream) {
            EXPECT_TRUE((*next_stream)->connected());
            (*next_stream)->close();
        }
        for (auto& s : held) {
            s->close();
        }
        conn.close();
    }());
}

TEST(QuicConnectionComponentTest, ConnectionClose_ActiveWaitersAndPeerClose_WakeWaitersAndGateReconnect) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::CLOSE_CONN_ON_TRIGGER);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::QuicOptions qopts;
    qopts.incoming_streams = net::QuicIncomingStreamPolicy::ACCEPT;

    // 1. Local conn.close() wakes parked read_some() and accept_stream() immediately.
    {
        net::OpenSslQuicConnection conn(loopback, server.port(), quic_ctx, {}, make_test_tls_options(), qopts);
        coro::Loop loop;
        coro::run(loop, [&]() -> coro::Task<void> {
            const auto connected = co_await conn.ensure_connected();
            EXPECT_TRUE(connected.has_value());
            if (!connected) {
                co_return;
            }
            auto s = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(s.has_value());
            if (!s) {
                co_return;
            }
            const std::array<std::uint8_t, 1> silent{'S'};
            EXPECT_TRUE((co_await (*s)->send_all(silent)).has_value());

            std::array<std::uint8_t, 16> buf{};
            std::expected<std::size_t, net::QuicStreamError> read_res;
            std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError> accept_res;
            coro::Notification read_entering;
            coro::Notification accept_entering;

            auto run_read = [](net::QuicStream& st, std::span<std::uint8_t> b, coro::Notification& entering,
                               std::expected<std::size_t, net::QuicStreamError>& out) -> coro::Task<void> {
                entering.notify();
                out = co_await st.read_some(b);
            };
            auto run_accept =
                [](net::OpenSslQuicConnection& c, coro::Notification& entering,
                   std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>& out) -> coro::Task<void> {
                entering.notify();
                out = co_await c.accept_stream();
            };
            auto run_close = [](net::OpenSslQuicConnection& c, coro::Notification& r_enter,
                                coro::Notification& a_enter) -> coro::Task<void> {
                co_await r_enter.wait();
                co_await a_enter.wait();
                const auto sync = to_bytes("sync-silent");
                EXPECT_TRUE((co_await c.exchange_stream(sync, 64)).has_value());
                c.close();
            };
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_read(**s, buf, read_entering, read_res));
                group.spawn(run_accept(conn, accept_entering, accept_res));
                group.spawn(run_close(conn, read_entering, accept_entering));
                co_return;
            });

            EXPECT_FALSE(read_res.has_value());
            if (!read_res) {
                EXPECT_EQ(read_res.error().code(), net::QuicStreamErrorCode::CONNECTION_FAILED);
            }
            EXPECT_FALSE(accept_res.has_value());
            if (!accept_res) {
                EXPECT_EQ(accept_res.error().code(), net::QuicStreamErrorCode::CONNECTION_FAILED);
            }
        }());
    }

    // 2. Peer CONNECTION_CLOSE(0x4242) wakes parked readers with app error,
    //    blocks reconnect while stale stream is unclosed (even after close()),
    //    and allows reconnect once closed.
    {
        net::OpenSslQuicConnection conn(loopback, server.port(), quic_ctx, {}, make_test_tls_options(), qopts);
        coro::Loop loop;
        coro::run(loop, [&]() -> coro::Task<void> {
            const auto connected = co_await conn.ensure_connected();
            EXPECT_TRUE(connected.has_value());
            if (!connected) {
                co_return;
            }
            auto silent_stream = co_await conn.open_stream(net::QuicStreamType::BIDI);
            auto trigger_stream = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(silent_stream.has_value() && trigger_stream.has_value());
            if (!silent_stream || !trigger_stream) {
                co_return;
            }

            const std::array<std::uint8_t, 1> silent_byte{'S'};
            const std::array<std::uint8_t, 1> close_byte{'C'};
            EXPECT_TRUE((co_await (*silent_stream)->send_all(silent_byte)).has_value());

            std::array<std::uint8_t, 16> buf{};
            std::expected<std::size_t, net::QuicStreamError> silent_res;
            coro::Notification read_entering;

            auto run_read = [](net::QuicStream& st, std::span<std::uint8_t> b, coro::Notification& entering,
                               std::expected<std::size_t, net::QuicStreamError>& out) -> coro::Task<void> {
                entering.notify();
                out = co_await st.read_some(b);
            };
            auto run_trigger_close = [](net::OpenSslQuicConnection& c, net::QuicStream& st,
                                        coro::Notification& entering,
                                        std::span<const std::uint8_t> b) -> coro::Task<void> {
                co_await entering.wait();
                const auto sync = to_bytes("sync-silent");
                EXPECT_TRUE((co_await c.exchange_stream(sync, 64)).has_value());
                [[maybe_unused]] const auto sent = co_await st.send_all(b);
            };
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_read(**silent_stream, buf, read_entering, silent_res));
                group.spawn(run_trigger_close(conn, **trigger_stream, read_entering, close_byte));
                co_return;
            });

            co_await expect_peer_close_observed(conn, silent_res, 0x4242U);
            EXPECT_FALSE(conn.connected());

            // Stale unclosed streams prevent reconnect in FAILED state, even after close().
            EXPECT_FALSE((co_await conn.ensure_connected()).has_value());
            conn.close();
            EXPECT_FALSE((co_await conn.ensure_connected()).has_value());

            // Closing/releasing stale streams allows clean reconnect.
            (*silent_stream)->close();
            (*trigger_stream)->close();
            EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
            EXPECT_TRUE(conn.connected());
            conn.close();
        }());
    }
}

TEST(QuicConnectionComponentTest, CancelScope_ParkedReadAndAccept_PropagatesCancelAndKeepsConnectionHealthy) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::ECHO);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::QuicOptions qopts;
    qopts.incoming_streams = net::QuicIncomingStreamPolicy::ACCEPT;
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options(), qopts);

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }

        auto s = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(s.has_value());
        if (!s) {
            co_return;
        }

        bool accept_cancelled = false;
        bool read_cancelled = false;
        coro::CancelScope* accept_scope = nullptr;
        coro::CancelScope* read_scope = nullptr;
        coro::Notification accept_entered;
        coro::Notification read_entered;
        std::array<std::uint8_t, 16> buf{};

        auto run_accept = [](net::OpenSslQuicConnection& c, coro::CancelScope*& slot, coro::Notification& entered,
                             bool& cancelled) -> coro::Task<void> {
            const auto outcome = co_await coro::with_cancel_scope(
                [&](coro::CancelScope& scope)
                    -> coro::Task<std::expected<std::unique_ptr<net::QuicStream>, net::QuicStreamError>> {
                    CancelScopeSlotGuard guard{slot};
                    slot = &scope;
                    entered.notify();
                    co_return co_await c.accept_stream();
                });
            cancelled = outcome.cancelled;
        };
        auto run_read = [](net::QuicStream& st, std::span<std::uint8_t> b, coro::CancelScope*& slot,
                           coro::Notification& entered, bool& cancelled) -> coro::Task<void> {
            const auto outcome = co_await coro::with_cancel_scope(
                [&](coro::CancelScope& scope) -> coro::Task<std::expected<std::size_t, net::QuicStreamError>> {
                    CancelScopeSlotGuard guard{slot};
                    slot = &scope;
                    entered.notify();
                    co_return co_await st.read_some(b);
                });
            cancelled = outcome.cancelled;
        };
        auto run_canceller = [](net::OpenSslQuicConnection& c, coro::Notification& a_ent, coro::Notification& r_ent,
                                coro::CancelScope*& a_slot, coro::CancelScope*& r_slot) -> coro::Task<void> {
            co_await a_ent.wait();
            co_await r_ent.wait();
            // Round-trip a real loopback stream so both parked waiters are guaranteed suspended in IoPump.
            const auto trigger = to_bytes("trigger");
            EXPECT_TRUE((co_await c.exchange_stream(trigger, 32)).has_value());
            if (a_slot != nullptr) {
                a_slot->cancel();
            }
            if (r_slot != nullptr) {
                r_slot->cancel();
            }
        };

        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_accept(conn, accept_scope, accept_entered, accept_cancelled));
            group.spawn(run_read(**s, buf, read_scope, read_entered, read_cancelled));
            group.spawn(run_canceller(conn, accept_entered, read_entered, accept_scope, read_scope));
            co_return;
        });

        EXPECT_TRUE(accept_cancelled);
        EXPECT_TRUE(read_cancelled);
        (*s)->close();

        // Connection stays healthy for a subsequent exchange.
        const auto msg = to_bytes("ok");
        const auto resp = co_await conn.exchange_stream(msg, 32);
        EXPECT_TRUE(resp.has_value());
        if (resp) {
            EXPECT_EQ(*resp, msg);
        }
        conn.close();
    }());
}

TEST(QuicConnectionComponentTest, Reset_InvalidCodePostFinishPeerUniAndLocalUni_EnforcesContract) {
    const EphemeralCert cert = generate_self_signed_cert();
    const auto loopback = *domain::InetAddress::parse("127.0.0.1");

    // 1. Out-of-range code, post-finish BIDI, and local UNI reset on ECHO server.
    {
        LoopbackQuicServer server(cert, ServerMode::ECHO);
        auto quic_ctx = make_quic_context(cert);
        net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

        coro::Loop loop;
        coro::run(loop, [&]() -> coro::Task<void> {
            EXPECT_TRUE((co_await conn.ensure_connected()).has_value());

            // Out-of-range error code (> 2^62 - 1) returns INVALID_STATE without mutating the stream.
            auto bidi = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(bidi.has_value());
            if (!bidi) {
                co_return;
            }
            const auto bad_code = co_await (*bidi)->reset(net::MAX_QUIC_APP_ERROR_CODE + 1U);
            EXPECT_FALSE(bad_code.has_value());
            if (!bad_code) {
                EXPECT_EQ(bad_code.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
            }
            EXPECT_EQ((*bidi)->state(), net::QuicStreamState::OPEN);

            // Post-finish reset returns INVALID_STATE while the receive half still reads the echo.
            const auto hello = to_bytes("hello");
            EXPECT_TRUE((co_await (*bidi)->send_all(hello)).has_value());
            EXPECT_TRUE((co_await (*bidi)->finish()).has_value());
            const auto post_fin = co_await (*bidi)->reset(0x42U);
            EXPECT_FALSE(post_fin.has_value());
            if (!post_fin) {
                EXPECT_EQ(post_fin.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
            }
            EXPECT_EQ((*bidi)->state(), net::QuicStreamState::HALF_CLOSED_LOCAL);

            std::string echoed(hello.size(), '\0');
            EXPECT_TRUE((co_await (*bidi)->read_exact(
                             std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(echoed.data()), echoed.size())))
                            .has_value());
            EXPECT_EQ(echoed, "hello");
            std::array<std::uint8_t, 4> eof_buf{};
            EXPECT_EQ((co_await (*bidi)->read_some(eof_buf)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
            EXPECT_EQ((*bidi)->state(), net::QuicStreamState::CLOSED);

            // Local UNI stream with open write side succeeds and delivers RESET_STREAM(0x99).
            auto local_uni = co_await conn.open_stream(net::QuicStreamType::UNI);
            EXPECT_TRUE(local_uni.has_value());
            if (!local_uni) {
                co_return;
            }
            const auto partial = to_bytes("partial");
            EXPECT_TRUE((co_await (*local_uni)->send_all(partial)).has_value());
            EXPECT_TRUE((co_await (*local_uni)->reset(0x99U)).has_value());
            EXPECT_EQ((*local_uni)->state(), net::QuicStreamState::RESET);
            EXPECT_EQ(conn.active_stream_count(), 0U);

            const auto sync = to_bytes("sync-reset");
            EXPECT_TRUE((co_await conn.exchange_stream(sync, 64)).has_value());
            conn.close();
        }());

        EXPECT_GE(server.client_reset_seen(), 1);
        EXPECT_EQ(server.last_client_reset_code(), 0x99U);
    }

    // 2. Peer-initiated UNI stream rejects reset() with INVALID_STATE and keeps reading cleanly.
    {
        LoopbackQuicServer server(cert, ServerMode::SERVER_PUSH_STREAMS);
        auto quic_ctx = make_quic_context(cert);
        net::QuicOptions qopts;
        qopts.incoming_streams = net::QuicIncomingStreamPolicy::ACCEPT;
        net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options(),
                                        qopts);

        coro::Loop loop;
        coro::run(loop, [&]() -> coro::Task<void> {
            EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
            for (int i = 0; i < 2; ++i) {
                auto accepted = co_await conn.accept_stream();
                EXPECT_TRUE(accepted.has_value());
                if (!accepted) {
                    co_return;
                }
                auto& s = **accepted;
                if (s.type() == net::QuicStreamType::UNI) {
                    const auto bad_reset = co_await s.reset(0x42U);
                    EXPECT_FALSE(bad_reset.has_value());
                    if (!bad_reset) {
                        EXPECT_EQ(bad_reset.error().code(), net::QuicStreamErrorCode::INVALID_STATE);
                    }
                    std::string body(16U, '\0');
                    EXPECT_TRUE((co_await s.read_exact(std::span<std::uint8_t>(
                                     reinterpret_cast<std::uint8_t*>(body.data()), body.size())))
                                    .has_value());
                    EXPECT_EQ(body, "server-uni-hello");
                    std::array<std::uint8_t, 4> eof_buf{};
                    EXPECT_EQ((co_await s.read_some(eof_buf)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
                    EXPECT_EQ(s.state(), net::QuicStreamState::CLOSED);
                } else {
                    s.close();
                }
            }
            conn.close();
        }());
    }
}

TEST(QuicConnectionComponentTest, RemoteReset_TerminalAndHalfReset_ReleasesStreamAndAllowsReconnect) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::RESET_MATRIX);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::QuicOptions qopts;
    qopts.incoming_streams = net::QuicIncomingStreamPolicy::ACCEPT;
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options(), qopts);

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());

        // 1. Peer-initiated UNI stream reset by peer releases immediately without close().
        auto peer_uni = co_await conn.accept_stream();
        EXPECT_TRUE(peer_uni.has_value());
        if (!peer_uni) {
            co_return;
        }
        EXPECT_EQ((*peer_uni)->type(), net::QuicStreamType::UNI);
        {
            std::array<std::uint8_t, 16> buf{};
            const auto r = co_await (*peer_uni)->read_some(buf);
            EXPECT_FALSE(r.has_value());
            if (!r) {
                EXPECT_EQ(r.error().code(), net::QuicStreamErrorCode::STREAM_RESET);
                EXPECT_EQ(r.error().app_error_code(), 0x2468U);
            }
            EXPECT_EQ((*peer_uni)->state(), net::QuicStreamState::RESET);
            EXPECT_EQ(conn.active_stream_count(), 0U);
        }

        // 2. BIDI stream after finish() + peer RESET_STREAM(0x1337) releases immediately without close().
        auto bidi_reset = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(bidi_reset.has_value());
        if (!bidi_reset) {
            co_return;
        }
        {
            const std::array<std::uint8_t, 1> trigger{'R'};
            EXPECT_TRUE((co_await (*bidi_reset)->send_all(trigger)).has_value());
            EXPECT_TRUE((co_await (*bidi_reset)->finish()).has_value());
            std::array<std::uint8_t, 16> buf{};
            const auto r = co_await (*bidi_reset)->read_some(buf);
            EXPECT_FALSE(r.has_value());
            if (!r) {
                EXPECT_EQ(r.error().code(), net::QuicStreamErrorCode::STREAM_RESET);
                EXPECT_EQ(r.error().app_error_code(), 0x1337U);
            }
            EXPECT_EQ((*bidi_reset)->state(), net::QuicStreamState::RESET);
            EXPECT_EQ(conn.active_stream_count(), 0U);
        }

        // 3. Local UNI stream receiving peer STOP_SENDING releases immediately without close().
        auto local_uni = co_await conn.open_stream(net::QuicStreamType::UNI);
        EXPECT_TRUE(local_uni.has_value());
        if (!local_uni) {
            co_return;
        }
        {
            const std::array<std::uint8_t, 1> trigger{'U'};
            EXPECT_TRUE((co_await (*local_uni)->send_all(trigger)).has_value());
            // Wait until the server has aborted the UNI stream (emitting STOP_SENDING).
            const auto sync_abort = to_bytes("sync-uni-abort");
            EXPECT_TRUE((co_await conn.exchange_stream(sync_abort, 64)).has_value());

            const std::array<std::uint8_t, 1> more{'x'};
            const auto write_res = co_await (*local_uni)->send_some(more);
            EXPECT_FALSE(write_res.has_value());
            if (!write_res) {
                EXPECT_EQ(write_res.error().code(), net::QuicStreamErrorCode::STREAM_RESET);
            }
            // reset() on a STOP_SENDING stream reports STREAM_RESET rather than fake success.
            const auto reset_after_stop = co_await (*local_uni)->reset(0x55U);
            EXPECT_FALSE(reset_after_stop.has_value());
            if (!reset_after_stop) {
                EXPECT_EQ(reset_after_stop.error().code(), net::QuicStreamErrorCode::STREAM_RESET);
            }
            EXPECT_EQ((*local_uni)->state(), net::QuicStreamState::RESET);
            EXPECT_EQ(conn.active_stream_count(), 0U);
        }

        // 4. BIDI half-reset: peer RESET_STREAM aborts only receive half while local write half remains usable,
        //    and finishing the write half then releases the terminal stream immediately.
        auto half_reset = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(half_reset.has_value());
        if (!half_reset) {
            co_return;
        }
        {
            const std::array<std::uint8_t, 1> head{'H'};
            EXPECT_TRUE((co_await (*half_reset)->send_all(head)).has_value());
            std::array<std::uint8_t, 16> buf{};
            const auto r = co_await (*half_reset)->read_some(buf);
            EXPECT_FALSE(r.has_value());
            if (!r) {
                EXPECT_EQ(r.error().code(), net::QuicStreamErrorCode::STREAM_RESET);
                EXPECT_EQ(r.error().app_error_code(), 0x1337U);
            }
            EXPECT_EQ((*half_reset)->state(), net::QuicStreamState::RESET);
            EXPECT_EQ(conn.active_stream_count(), 1U);

            const auto tail = to_bytes("-tail");
            EXPECT_TRUE((co_await (*half_reset)->send_all(tail)).has_value());
            EXPECT_TRUE((co_await (*half_reset)->finish()).has_value());
            EXPECT_EQ(conn.active_stream_count(), 0U);

            const auto sync_half = to_bytes("sync-half-reset");
            EXPECT_TRUE((co_await conn.exchange_stream(sync_half, 64)).has_value());
        }

        // 5. Retain all 4 terminal-reset streams WITHOUT calling close(), then trigger peer CONNECTION_CLOSE.
        //    Reconnect must succeed immediately because terminal-reset streams are not stale failed streams.
        {
            auto trigger = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(trigger.has_value());
            if (!trigger) {
                co_return;
            }
            const std::array<std::uint8_t, 1> close_byte{'C'};
            [[maybe_unused]] const auto sent = co_await (*trigger)->send_all(close_byte);
            std::array<std::uint8_t, 16> buf{};
            const auto closed = co_await (*trigger)->read_some(buf);
            co_await expect_peer_close_observed(conn, closed, 0x4242U);
            (*trigger)->close();
        }
        EXPECT_FALSE(conn.connected());
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        EXPECT_TRUE(conn.connected());
        conn.close();
    }());

    EXPECT_EQ(server.half_reset_write_count(), 1);
    EXPECT_EQ(server.connection_count(), 2);
}

TEST(QuicConnectionComponentTest, ReadFailureClassification_FinishedWithResidualData_DoesNotMapToEof) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::ECHO);
    const auto loopback = *domain::InetAddress::parse("127.0.0.1");

    // 1. OpenSslQuicStream drains all residual bytes 1 byte at a time before yielding END_OF_STREAM.
    {
        auto quic_ctx = make_quic_context(cert);
        net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());
        coro::Loop loop;
        coro::run(loop, [&]() -> coro::Task<void> {
            EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
            auto s = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(s.has_value());
            if (!s) {
                co_return;
            }
            const auto payload = to_bytes("residual-payload");
            EXPECT_TRUE((co_await (*s)->send_all(payload)).has_value());
            EXPECT_TRUE((co_await (*s)->finish()).has_value());

            std::string drained;
            std::array<std::uint8_t, 1> one{};
            for (;;) {
                const auto r = co_await (*s)->read_some(one);
                if (!r) {
                    EXPECT_EQ(r.error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
                    break;
                }
                EXPECT_EQ(*r, 1U);
                drained.push_back(static_cast<char>(one[0]));
            }
            EXPECT_EQ(drained, "residual-payload");
            conn.close();
        }());
    }

    // 2. Directly verify classify_stream_failure(..., READ) never maps SSL_STREAM_STATE_FINISHED to END_OF_STREAM.
    {
        SslCtxPtr ctx{SSL_CTX_new(OSSL_QUIC_client_method())};
        ASSERT_NE(ctx, nullptr);
        ASSERT_EQ(SSL_CTX_load_verify_locations(ctx.get(), cert.pem_path.c_str(), nullptr), 1);

        auto fd_exp = net::detail::open_udp_socket(domain::AddressFamily::IPV4);
        ASSERT_TRUE(fd_exp.has_value());
        support::UniqueFd fd = std::move(*fd_exp);
        ASSERT_TRUE(net::detail::connect_udp_socket(fd.get(), loopback, server.port()).has_value());

        const auto peer_addr = net::SocketAddr::from_inet(loopback, server.port());
        ASSERT_TRUE(peer_addr.has_value());

        struct BioAddrDeleter {
            void operator()(BIO_ADDR* a) const noexcept { BIO_ADDR_free(a); }
        };

        std::unique_ptr<BIO_ADDR, BioAddrDeleter> bio_addr{BIO_ADDR_new()};
        ASSERT_NE(bio_addr, nullptr);
        const auto* sin = reinterpret_cast<const sockaddr_in*>(peer_addr->raw());
        ASSERT_EQ(BIO_ADDR_rawmake(bio_addr.get(), AF_INET, &sin->sin_addr, sizeof(sin->sin_addr), sin->sin_port), 1);

        SslPtr raw_conn{SSL_new(ctx.get())};
        ASSERT_NE(raw_conn, nullptr);
        BIO* bio = BIO_new_dgram(fd.get(), BIO_NOCLOSE);
        ASSERT_NE(bio, nullptr);
        SSL_set_bio(raw_conn.get(), bio, bio);
        ASSERT_EQ(SSL_set1_initial_peer_addr(raw_conn.get(), bio_addr.get()), 1);
        ASSERT_EQ(SSL_set_blocking_mode(raw_conn.get(), 0), 1);
        ASSERT_EQ(SSL_set_default_stream_mode(raw_conn.get(), SSL_DEFAULT_STREAM_MODE_NONE), 1);
        const auto tls_opts = make_test_tls_options();
        ASSERT_EQ(SSL_set_alpn_protos(raw_conn.get(), tls_opts.alpn_proto.data(),
                                      static_cast<unsigned int>(tls_opts.alpn_proto.size())),
                  0);

        auto pump_raw = [&]() {
            SSL_handle_events(raw_conn.get());
            timeval tv{};
            int is_infinite = 1;
            int timeout_ms = -1;
            if (SSL_get_event_timeout(raw_conn.get(), &tv, &is_infinite) == 1 && is_infinite == 0) {
                const long long ms =
                    static_cast<long long>(tv.tv_sec) * 1000LL + (static_cast<long long>(tv.tv_usec) + 999LL) / 1000LL;
                timeout_ms = ms <= 0 ? 0 : static_cast<int>(std::min<long long>(ms, 1000));
            }
            pollfd pfd{.fd = fd.get(), .events = POLLIN, .revents = 0};
            [[maybe_unused]] const int rc = ::poll(&pfd, 1, timeout_ms);
            SSL_handle_events(raw_conn.get());
        };

        for (;;) {
            const int ok = SSL_connect(raw_conn.get());
            if (ok == 1) {
                SSL_handle_events(raw_conn.get());
                break;
            }
            const int err = SSL_get_error(raw_conn.get(), ok);
            ASSERT_TRUE(err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE);
            pump_raw();
        }

        SslPtr raw_stream{SSL_new_stream(raw_conn.get(), 0)};
        ASSERT_NE(raw_stream, nullptr);
        const auto payload = to_bytes("residual-payload");
        std::size_t written = 0;
        ASSERT_EQ(SSL_write_ex(raw_stream.get(), payload.data(), payload.size(), &written), 1);
        ASSERT_EQ(written, payload.size());
        ASSERT_EQ(SSL_stream_conclude(raw_stream.get(), 0), 1);
        SSL_handle_events(raw_conn.get());

        // Read the first byte so the echoed stream data and FIN have arrived, then check
        // classify_stream_failure() both while residual data remains and after ZERO_RETURN.
        std::string drained;
        std::uint8_t first_byte = 0;
        for (;;) {
            std::size_t n = 0;
            const int ok = SSL_read_ex(raw_stream.get(), &first_byte, 1, &n);
            if (ok == 1 && n == 1) {
                drained.push_back(static_cast<char>(first_byte));
                break;
            }
            const int err = SSL_get_error(raw_stream.get(), ok);
            ASSERT_TRUE(err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE);
            pump_raw();
        }

        const std::uint64_t sid = SSL_get_stream_id(raw_stream.get());
        const auto mid_classified =
            net::quic::classify_stream_failure(raw_conn.get(), raw_stream.get(), net::quic::StreamDirection::READ, sid);
        EXPECT_EQ(mid_classified.code(), net::QuicStreamErrorCode::CONNECTION_FAILED);

        // Drain the rest until SSL_ERROR_ZERO_RETURN confirms EOF, then re-verify classifier.
        for (;;) {
            std::array<std::uint8_t, 32> buf{};
            std::size_t n = 0;
            const int ok = SSL_read_ex(raw_stream.get(), buf.data(), buf.size(), &n);
            if (ok == 1 && n > 0) {
                drained.append(reinterpret_cast<const char*>(buf.data()), n);
                continue;
            }
            const int err = SSL_get_error(raw_stream.get(), ok);
            if (err == SSL_ERROR_ZERO_RETURN) {
                break;
            }
            ASSERT_TRUE(err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE);
            pump_raw();
        }
        EXPECT_EQ(drained, "residual-payload");
        EXPECT_EQ(SSL_get_stream_read_state(raw_stream.get()), SSL_STREAM_STATE_FINISHED);
        const auto post_eof_classified =
            net::quic::classify_stream_failure(raw_conn.get(), raw_stream.get(), net::quic::StreamDirection::READ, sid);
        EXPECT_EQ(post_eof_classified.code(), net::QuicStreamErrorCode::CONNECTION_FAILED);
    }
}

TEST(QuicConnectionComponentTest, Close_WithQueuedEnsureConnected_AbortsQueuedWaiterAndAllowsLaterReconnect) {
    const EphemeralCert cert = generate_self_signed_cert();
    auto quic_ctx = make_quic_context(cert);
    const auto loopback = *domain::InetAddress::parse("127.0.0.1");

    // 1. A second ensure_connected() queued on connect_mutex_ before close() must fail
    //    with CONNECTION_FAILED instead of dialing a new session after close().
    {
        auto blackhole_fd = net::detail::open_udp_socket(domain::AddressFamily::IPV4);
        ASSERT_TRUE(blackhole_fd.has_value());
        ASSERT_TRUE(net::detail::bind_local(blackhole_fd->get(), loopback, 0).has_value());
        const auto blackhole_port = net::detail::local_port(blackhole_fd->get());
        ASSERT_TRUE(blackhole_port.has_value());

        net::OpenSslQuicConnection conn(loopback, *blackhole_port, quic_ctx, {}, make_test_tls_options());

        std::expected<void, net::IoError> first_res;
        std::expected<void, net::IoError> queued_res;
        coro::Notification first_entered;
        coro::Notification queued_entered;

        auto run_first = [](net::OpenSslQuicConnection& c, coro::Notification& entered,
                            std::expected<void, net::IoError>& out) -> coro::Task<void> {
            entered.notify();
            out = co_await c.ensure_connected();
        };
        auto run_queued = [](net::OpenSslQuicConnection& c, coro::Notification& wait_first, coro::Notification& entered,
                             std::expected<void, net::IoError>& out) -> coro::Task<void> {
            co_await wait_first.wait();
            entered.notify();
            out = co_await c.ensure_connected();
        };
        auto run_close = [](net::OpenSslQuicConnection& c, coro::Notification& wait_queued) -> coro::Task<void> {
            co_await wait_queued.wait();
            // Yield past both ensure_connected() entry checkpoints so the first task
            // holds connect_mutex_ in handshake() and the second is queued on connect_mutex_.
            co_await coro::checkpoint();
            co_await coro::checkpoint();
            c.close();
        };

        coro::Loop loop;
        coro::run(loop, [&]() -> coro::Task<void> {
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_first(conn, first_entered, first_res));
                group.spawn(run_queued(conn, first_entered, queued_entered, queued_res));
                group.spawn(run_close(conn, queued_entered));
                co_return;
            });
        }());

        EXPECT_FALSE(first_res.has_value());
        if (!first_res) {
            EXPECT_EQ(first_res.error(), net::IoError::CONNECTION_FAILED);
        }
        EXPECT_FALSE(queued_res.has_value());
        if (!queued_res) {
            EXPECT_EQ(queued_res.error(), net::IoError::CONNECTION_FAILED);
        }
        EXPECT_FALSE(conn.connected());
    }

    // 2. Calling ensure_connected() AFTER close() still establishes a fresh session.
    {
        LoopbackQuicServer server(cert, ServerMode::ECHO);
        net::OpenSslQuicConnection conn(loopback, server.port(), quic_ctx, {}, make_test_tls_options());

        coro::Loop loop;
        coro::run(loop, [&]() -> coro::Task<void> {
            EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
            conn.close();
            EXPECT_FALSE(conn.connected());
            EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
            EXPECT_TRUE(conn.connected());
            const auto msg = to_bytes("after-close");
            const auto resp = co_await conn.exchange_stream(msg, 32);
            EXPECT_TRUE(resp.has_value());
            if (resp) {
                EXPECT_EQ(*resp, msg);
            }
            conn.close();
        }());
        EXPECT_EQ(server.connection_count(), 2);
    }

    // 3. close() firing during ensure_connected()'s very first checkpoint must
    //    abort connect without dialing a session.
    {
        LoopbackQuicServer server(cert, ServerMode::ECHO);
        net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

        std::expected<void, net::IoError> connect_res;
        coro::Notification entered;
        auto run_connect = [](net::OpenSslQuicConnection& c, coro::Notification& ent,
                              std::expected<void, net::IoError>& out) -> coro::Task<void> {
            ent.notify();
            out = co_await c.ensure_connected();
        };
        auto run_close = [](net::OpenSslQuicConnection& c, coro::Notification& ent) -> coro::Task<void> {
            co_await ent.wait();
            // One checkpoint lands exactly inside ensure_connected()'s first checkpoint.
            co_await coro::checkpoint();
            c.close();
        };

        coro::Loop loop;
        coro::run(loop, [&]() -> coro::Task<void> {
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(run_connect(conn, entered, connect_res));
                group.spawn(run_close(conn, entered));
                co_return;
            });
        }());

        EXPECT_FALSE(connect_res.has_value());
        if (!connect_res) {
            EXPECT_EQ(connect_res.error(), net::IoError::CONNECTION_FAILED);
        }
        EXPECT_FALSE(conn.connected());
        EXPECT_EQ(server.connection_count(), 0);
    }
}

TEST(QuicConnectionComponentTest, SendSome_CancelledWhileBlocked_RetriesWithDifferentSpanAndPreservesConnection) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::HOLD_STREAM_READ);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());
        auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(opened.has_value());
        if (!opened) {
            co_return;
        }
        auto& stream = **opened;
        EXPECT_EQ(stream.id(), 0U);
        if (stream.id() != 0U) {
            co_return;
        }

        // Fill stream 0's flow-control window until send_some() genuinely parks.
        const std::vector<std::uint8_t> fill_chunk(64U * 1024U, std::uint8_t{'A'});
        std::size_t bytes_written = 0;
        std::uint64_t writes_started = 0;
        std::uint64_t writes_completed = 0;
        bool write_error = false;
        bool writer_cancelled = false;
        coro::CancelScope* writer_scope = nullptr;
        coro::Notification writer_entered;

        auto run_fill = [&]() -> coro::Task<void> {
            const auto outcome = co_await coro::with_cancel_scope(
                [&](coro::CancelScope& scope) -> coro::Task<std::expected<void, net::QuicStreamError>> {
                    CancelScopeSlotGuard guard{writer_scope};
                    writer_scope = &scope;
                    writer_entered.notify();
                    for (;;) {
                        ++writes_started;
                        const auto sent = co_await stream.send_some(fill_chunk);
                        if (!sent) {
                            write_error = true;
                            co_return std::unexpected(sent.error());
                        }
                        bytes_written += *sent;
                        ++writes_completed;
                    }
                });
            writer_cancelled = outcome.cancelled;
        };
        auto run_cancel_when_parked = [&]() -> coro::Task<void> {
            co_await writer_entered.wait();
            for (int attempt = 0; attempt < 256; ++attempt) {
                const std::uint64_t snap = writes_started;
                const auto sync = to_bytes("sync");
                EXPECT_TRUE((co_await conn.exchange_stream(sync, 16)).has_value());
                if (write_error) {
                    co_return;
                }
                if (snap > 0 && writes_started == snap && writes_completed < snap) {
                    if (writer_scope != nullptr) {
                        writer_scope->cancel();
                    }
                    co_return;
                }
            }
            ADD_FAILURE() << "send_some() never blocked on peer flow control";
            if (writer_scope != nullptr) {
                writer_scope->cancel();
            }
        };

        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_fill());
            group.spawn(run_cancel_when_parked());
            co_return;
        });

        EXPECT_FALSE(write_error);
        EXPECT_TRUE(writer_cancelled);
        EXPECT_GT(bytes_written, 0U);
        EXPECT_TRUE(conn.connected());
        EXPECT_EQ(stream.state(), net::QuicStreamState::OPEN);

        // Retry directly via send_some() with a different buffer pointer and
        // smaller length; must not trigger SSL_R_BAD_WRITE_RETRY or fail the
        // shared connection.
        const auto suffix = to_bytes("after-cancel");
        std::expected<void, net::QuicStreamError> retry_res;
        std::vector<std::uint8_t> echoed;
        std::expected<void, net::QuicStreamError> read_res;

        auto run_retry_and_finish = [&]() -> coro::Task<void> {
            const auto first_retry = co_await stream.send_some(suffix);
            if (!first_retry) {
                retry_res = std::unexpected(first_retry.error());
                co_return;
            }
            if (*first_retry == 0U) {
                retry_res = std::unexpected(net::QuicStreamError::invalid_state(stream.id()));
                co_return;
            }
            const auto tail = std::span{suffix}.subspan(*first_retry);
            if (auto sent_tail = co_await stream.send_all(tail); !sent_tail) {
                retry_res = std::unexpected(sent_tail.error());
                co_return;
            }
            retry_res = co_await stream.finish();
        };
        auto run_release_after_retry_attempt = [&]() -> coro::Task<void> {
            // Confirm a sibling stream still succeeds before releasing stream 0 reads.
            const auto sync = to_bytes("sync2");
            EXPECT_TRUE((co_await conn.exchange_stream(sync, 16)).has_value());
            server.release_held_reads();
        };
        auto run_read_all = [&]() -> coro::Task<void> {
            std::array<std::uint8_t, 4096> buf{};
            for (;;) {
                const auto r = co_await stream.read_some(buf);
                if (!r) {
                    if (r.error().code() == net::QuicStreamErrorCode::END_OF_STREAM) {
                        read_res = {};
                    } else {
                        read_res = std::unexpected(r.error());
                    }
                    co_return;
                }
                const auto slice = std::span{buf}.first(*r);
                echoed.insert(echoed.end(), slice.begin(), slice.end());
            }
        };

        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_retry_and_finish());
            group.spawn(run_release_after_retry_attempt());
            group.spawn(run_read_all());
            co_return;
        });

        EXPECT_TRUE(retry_res.has_value());
        EXPECT_TRUE(read_res.has_value());
        EXPECT_TRUE(conn.connected());
        EXPECT_EQ(echoed.size(), bytes_written + suffix.size());
        if (echoed.size() == bytes_written + suffix.size()) {
            EXPECT_TRUE(std::ranges::all_of(std::span{echoed}.first(bytes_written),
                                            [](const std::uint8_t b) { return b == 'A'; }));
            EXPECT_EQ(as_text(std::span{echoed}.subspan(bytes_written)), "after-cancel");
        }
        conn.close();
    }());
}

TEST(QuicConnectionComponentTest, SendAllAndFinish_EmptySmallAndLargePayloads_DeliverPayloadAndFin) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::ECHO);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        EXPECT_TRUE((co_await conn.ensure_connected()).has_value());

        // 1. Small combined write+FIN.
        {
            auto s = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(s.has_value());
            if (!s) {
                co_return;
            }
            const auto msg = to_bytes("small-combined-fin");
            EXPECT_TRUE((co_await (*s)->send_all_and_finish(msg)).has_value());
            EXPECT_EQ((*s)->state(), net::QuicStreamState::HALF_CLOSED_LOCAL);
            // Empty repeat after FIN is idempotent.
            EXPECT_TRUE((co_await (*s)->send_all_and_finish({})).has_value());

            std::vector<std::uint8_t> rx(msg.size());
            EXPECT_TRUE((co_await (*s)->read_exact(rx)).has_value());
            EXPECT_EQ(rx, msg);
            std::array<std::uint8_t, 4> eof_buf{};
            EXPECT_EQ((co_await (*s)->read_some(eof_buf)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
            EXPECT_EQ((*s)->state(), net::QuicStreamState::CLOSED);
        }

        // 2. Empty send_all_and_finish({}) concludes cleanly.
        {
            auto s = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(s.has_value());
            if (!s) {
                co_return;
            }
            EXPECT_TRUE((co_await (*s)->send_all_and_finish({})).has_value());
            EXPECT_EQ((*s)->state(), net::QuicStreamState::HALF_CLOSED_LOCAL);
            std::array<std::uint8_t, 4> eof_buf{};
            EXPECT_EQ((co_await (*s)->read_some(eof_buf)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
            EXPECT_EQ((*s)->state(), net::QuicStreamState::CLOSED);
        }

        // 3. Large 512 KiB combined write+FIN with concurrent read.
        {
            constexpr std::size_t LARGE_BYTES = 512U * 1024U;
            std::vector<std::uint8_t> tx(LARGE_BYTES);
            for (std::size_t i = 0; i < LARGE_BYTES; ++i) {
                tx[i] = static_cast<std::uint8_t>((i * 29U + 7U) & 0xFFU);
            }
            auto s = co_await conn.open_stream(net::QuicStreamType::BIDI);
            EXPECT_TRUE(s.has_value());
            if (!s) {
                co_return;
            }
            std::vector<std::uint8_t> rx(LARGE_BYTES);
            std::expected<void, net::QuicStreamError> send_res;
            std::expected<void, net::QuicStreamError> read_res;

            auto do_send = [&]() -> coro::Task<void> { send_res = co_await (*s)->send_all_and_finish(tx); };
            auto do_read = [&]() -> coro::Task<void> { read_res = co_await (*s)->read_exact(rx); };
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                group.spawn(do_send());
                group.spawn(do_read());
                co_return;
            });

            EXPECT_TRUE(send_res.has_value());
            EXPECT_TRUE(read_res.has_value());
            EXPECT_EQ(rx, tx);
            std::array<std::uint8_t, 4> eof_buf{};
            EXPECT_EQ((co_await (*s)->read_some(eof_buf)).error().code(), net::QuicStreamErrorCode::END_OF_STREAM);
            EXPECT_EQ((*s)->state(), net::QuicStreamState::CLOSED);
        }

        conn.close();
    }());
}

TEST(QuicConnectionComponentDeathTest, Destructor_WithPendingOperation_Terminates) {
    // 1. Destroying OpenSslQuicConnection while ensure_connected() is parked terminates.
    EXPECT_DEATH(
        {
            const EphemeralCert cert = generate_self_signed_cert();
            auto quic_ctx = make_quic_context(cert);
            const auto loopback = *domain::InetAddress::parse("127.0.0.1");

            auto blackhole_fd = net::detail::open_udp_socket(domain::AddressFamily::IPV4);
            ASSERT_TRUE(blackhole_fd.has_value());
            ASSERT_TRUE(net::detail::bind_local(blackhole_fd->get(), loopback, 0).has_value());
            const auto blackhole_port = net::detail::local_port(blackhole_fd->get());
            ASSERT_TRUE(blackhole_port.has_value());

            auto conn = std::make_unique<net::OpenSslQuicConnection>(loopback, *blackhole_port, std::move(quic_ctx),
                                                                     net::ConnectOptions{}, make_test_tls_options());
            coro::Notification entered;
            auto run_connect = [](net::OpenSslQuicConnection& c, coro::Notification& ent) -> coro::Task<void> {
                ent.notify();
                [[maybe_unused]] const auto r = co_await c.ensure_connected();
            };
            auto destroy_early = [](std::unique_ptr<net::OpenSslQuicConnection>& owner,
                                    coro::Notification& ent) -> coro::Task<void> {
                co_await ent.wait();
                // Single checkpoint lands inside ensure_connected()'s first checkpoint.
                co_await coro::checkpoint();
                owner.reset();
            };
            coro::Loop loop;
            coro::run(loop, [&]() -> coro::Task<void> {
                co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                    group.spawn(run_connect(*conn, entered));
                    group.spawn(destroy_early(conn, entered));
                    co_return;
                });
            }());
        },
        "");

    // 2. Destroying OpenSslQuicStream while read_some() is parked terminates.
    EXPECT_DEATH(
        {
            const EphemeralCert cert = generate_self_signed_cert();
            LoopbackQuicServer server(cert, ServerMode::CLOSE_CONN_ON_TRIGGER);
            auto quic_ctx = make_quic_context(cert);
            const auto loopback = *domain::InetAddress::parse("127.0.0.1");
            net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

            coro::Loop loop;
            coro::run(loop, [&]() -> coro::Task<void> {
                [[maybe_unused]] const auto connected = co_await conn.ensure_connected();
                auto stream = std::move(*co_await conn.open_stream(net::QuicStreamType::BIDI));
                const std::array<std::uint8_t, 1> silent{'S'};
                [[maybe_unused]] const auto sent = co_await stream->send_all(silent);

                std::array<std::uint8_t, 16> buf{};
                coro::Notification entered;
                auto run_read = [](net::QuicStream& st, std::span<std::uint8_t> b,
                                   coro::Notification& ent) -> coro::Task<void> {
                    ent.notify();
                    [[maybe_unused]] const auto r = co_await st.read_some(b);
                };
                auto destroy_early = [](net::OpenSslQuicConnection& c, std::unique_ptr<net::QuicStream>& owner,
                                        coro::Notification& ent) -> coro::Task<void> {
                    co_await ent.wait();
                    const auto sync = to_bytes("sync-silent");
                    [[maybe_unused]] const auto ack = co_await c.exchange_stream(sync, 64);
                    owner.reset();
                };
                co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                    group.spawn(run_read(*stream, buf, entered));
                    group.spawn(destroy_early(conn, stream, entered));
                    co_return;
                });
            }());
        },
        "");
}

TEST(QuicConnectionComponentTest, SendAllAndFinish_WithConcurrentReadOnlyLeader_CompletesWithoutStall) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::ECHO);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    constexpr std::size_t LARGE_BYTES = 512U * 1024U;
    std::vector<std::uint8_t> tx_data(LARGE_BYTES);
    for (std::size_t i = 0; i < LARGE_BYTES; ++i) {
        tx_data[i] = static_cast<std::uint8_t>((i * 29U + 11U) & 0xFFU);
    }

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        const auto connected = co_await conn.ensure_connected();
        EXPECT_TRUE(connected.has_value());
        if (!connected) {
            co_return;
        }
        auto opened = co_await conn.open_stream(net::QuicStreamType::BIDI);
        EXPECT_TRUE(opened.has_value());
        if (!opened) {
            co_return;
        }
        auto& stream = **opened;

        std::vector<std::uint8_t> rx_data(LARGE_BYTES);
        std::expected<void, net::QuicStreamError> write_res;
        std::expected<void, net::QuicStreamError> read_res;
        coro::Notification reader_started;

        auto run_read = [](net::QuicStream& st, std::span<std::uint8_t> out, coro::Notification& started,
                           std::expected<void, net::QuicStreamError>& r_res) -> coro::Task<void> {
            started.notify();
            r_res = co_await st.read_exact(out);
        };
        auto run_write = [](net::QuicStream& st, std::span<const std::uint8_t> data, coro::Notification& started,
                            std::expected<void, net::QuicStreamError>& w_res) -> coro::Task<void> {
            co_await started.wait();
            co_await coro::checkpoint();
            co_await coro::checkpoint();
            w_res = co_await st.send_all_and_finish(data);
        };

        const auto outcome = co_await coro::with_timeout(std::chrono::seconds{10}, [&]() -> coro::Task<void> {
            co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
                // Start the reader first so it parks as a read-only IoPump leader.
                group.spawn(run_read(stream, rx_data, reader_started, read_res));
                group.spawn(run_write(stream, tx_data, reader_started, write_res));
                co_return;
            });
        });

        EXPECT_FALSE(outcome.timed_out);
        EXPECT_TRUE(write_res.has_value());
        EXPECT_TRUE(read_res.has_value());
        if (write_res && read_res) {
            EXPECT_EQ(rx_data, tx_data);
        }
        stream.close();
        conn.close();
    }());
}

TEST(QuicConnectionComponentTest, EnsureConnected_CloseDuringStartup_FailsWithoutEstablishing) {
    const EphemeralCert cert = generate_self_signed_cert();
    LoopbackQuicServer server(cert, ServerMode::ECHO);
    auto quic_ctx = make_quic_context(cert);

    const auto loopback = *domain::InetAddress::parse("127.0.0.1");
    net::OpenSslQuicConnection conn(loopback, server.port(), std::move(quic_ctx), {}, make_test_tls_options());

    coro::Loop loop;
    coro::run(loop, [&]() -> coro::Task<void> {
        coro::Notification started;
        std::expected<void, net::IoError> connect_res;

        auto run_connect = [](net::OpenSslQuicConnection& c, coro::Notification& st,
                              std::expected<void, net::IoError>& out) -> coro::Task<void> {
            st.notify();
            out = co_await c.ensure_connected();
        };
        auto run_close = [](net::OpenSslQuicConnection& c, coro::Notification& st) -> coro::Task<void> {
            co_await st.wait();
            // Land inside ensure_connected() / run_quic_handshake()'s startup checkpoints.
            co_await coro::checkpoint();
            co_await coro::checkpoint();
            c.close();
        };

        co_await coro::with_nursery([&](coro::Nursery& group) -> coro::Task<void> {
            group.spawn(run_connect(conn, started, connect_res));
            group.spawn(run_close(conn, started));
            co_return;
        });

        EXPECT_FALSE(connect_res.has_value());
        if (!connect_res) {
            EXPECT_EQ(connect_res.error(), net::IoError::CONNECTION_FAILED);
        }
        EXPECT_FALSE(conn.connected());
    }());
}

}  // namespace
