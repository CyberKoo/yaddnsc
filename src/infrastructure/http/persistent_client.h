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
#include "infrastructure/http/error.h"
#include "infrastructure/http/session.h"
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

    explicit PersistentClient(const std::string& base_url, Options options = {});

    PersistentClient(const PersistentClient&) = delete;
    PersistentClient& operator=(const PersistentClient&) = delete;
    PersistentClient(PersistentClient&&) = delete;
    PersistentClient& operator=(PersistentClient&&) = delete;
    ~PersistentClient();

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

public:
    PersistentClient(CreateKey, Origin origin, Options options);

private:
    Session session_;
};

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_PERSISTENT_CLIENT_H
