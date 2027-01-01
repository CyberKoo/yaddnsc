//
// http/detail — protocol-agnostic lost-connection retry and replay policy.
//

#include "retry_policy.h"

#include "infrastructure/http/error.h"

namespace http::detail {
namespace {

/// Methods safe to replay after a rebuilt connection (RFC 9110 §9.2.2).
[[nodiscard]] bool is_idempotent(const Method method) noexcept {
    return method == Method::GET || method == Method::HEAD || method == Method::OPTIONS || method == Method::PUT ||
           method == Method::DELETE;
}

}  // namespace

bool may_replay(const Method method, const bool replay_safe, const bool reused) noexcept {
    return is_idempotent(method) || (replay_safe && reused);
}

bool should_retry_exchange(const ExchangeFailure& failure, const Method method, const bool replay_safe,
                           const bool reused, const int attempt) noexcept {
    return attempt == 0 && (failure.definitely_unprocessed || (failure.error.code == ErrorCode::CONNECTION_LOST &&
                                                               may_replay(method, replay_safe, reused)));
}

}  // namespace http::detail
