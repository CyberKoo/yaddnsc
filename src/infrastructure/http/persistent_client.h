//
// http — persistent client: fixed origin, reused connection.
//
// Same-origin exchanges reuse one connection (HTTP/1.1 persists by default;
// HTTP/1.0 only after explicit `Connection: keep-alive`). A redirect that leaves
// the origin is followed with a one-shot transient exchange, because the
// persistent connection belongs to its own origin.
//

#ifndef YADDNSC_INFRASTRUCTURE_HTTP_PERSISTENT_CLIENT_H
#define YADDNSC_INFRASTRUCTURE_HTTP_PERSISTENT_CLIENT_H

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

#include "coro/task.hpp"
#include "infrastructure/http/detail/session.h"
#include "infrastructure/http/error.h"
#include "infrastructure/http/types.h"

namespace http {

/// HTTP client bound to one origin.
///
/// Ownership: owns its session (and therefore its connection). The returned task
/// borrows `this`.
/// Failure: create() returns expected<..., Error>; the constructor rejects an
/// invalid base URL by throwing std::invalid_argument with a redacted URL.
/// Thread safety: loop-thread only; the session serializes concurrent exchanges.
class PersistentClient {
public:
    /// Checked factory returning an Error instead of throwing on invalid base_url.
    [[nodiscard]] static std::expected<std::unique_ptr<PersistentClient>, Error> create(std::string_view base_url,
                                                                                        Options options = {});

    explicit PersistentClient(std::string_view base_url, Options options = {});

    PersistentClient(const PersistentClient&) = delete;
    PersistentClient& operator=(const PersistentClient&) = delete;
    PersistentClient(PersistentClient&&) = delete;
    PersistentClient& operator=(PersistentClient&&) = delete;
    ~PersistentClient();

    /// Exclusive admission lease on this client's underlying session mutex.
    /// Callers that compose separate admission and execution deadline scopes
    /// (such as DoH) acquire a Lease under the outer scope, then run exchange()
    /// under an inner deadline scope without double-locking.
    class Lease {
    public:
        Lease(Lease&& other) noexcept
            : client_(std::exchange(other.client_, nullptr)), guard_(std::move(other.guard_)) {}

        Lease& operator=(Lease&& other) noexcept {
            if (this != &other) {
                guard_ = std::move(other.guard_);
                client_ = std::exchange(other.client_, nullptr);
            }
            return *this;
        }

        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        ~Lease() = default;

        [[nodiscard]] coro::Task<std::expected<Response, Error>> exchange(std::string target, const Request& request);

    private:
        friend class PersistentClient;

        Lease(PersistentClient* client, coro::AsyncMutex::Guard guard) noexcept
            : client_(client), guard_(std::move(guard)) {}

        PersistentClient* client_{nullptr};
        coro::AsyncMutex::Guard guard_;
    };

    /// Acquire exclusive admission to the underlying persistent session.
    [[nodiscard]] coro::Task<std::expected<Lease, Error>> acquire();

    /// Execute one exchange against this client's origin. If @p target is an
    /// absolute URL, its scheme/host/port must match this client's origin; a
    /// mismatched origin is rejected with ErrorCode::INVALID_URL.
    [[nodiscard]] coro::Task<std::expected<Response, Error>> exchange(std::string target, const Request& request);

    void close() noexcept;

    [[nodiscard]] const std::string& scheme() const noexcept { return session_.scheme(); }

    [[nodiscard]] const std::string& host() const noexcept { return session_.host(); }

    [[nodiscard]] std::uint16_t port() const noexcept { return session_.port(); }

private:
    struct CreateKey {
        explicit CreateKey() = default;
    };

    [[nodiscard]] coro::Task<std::expected<Response, Error>> exchange_impl(std::string target, const Request& request,
                                                                           bool session_locked);

public:
    PersistentClient(CreateKey, Origin origin, Options options);

private:
    Session session_;
};

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_PERSISTENT_CLIENT_H
