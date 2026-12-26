#ifndef YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_REDIRECT_H
#define YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_REDIRECT_H

#include <map>
#include <optional>
#include <string>

#include "infrastructure/http/types.h"
#include "support/uri/uri.h"

namespace http {

/// Logical follow-up request carrying the already-resolved Uri so the redirect
/// loop never serializes and re-parses between hops.
struct RedirectPlan {
    Request next;
    support::Uri uri;
    Origin origin{};
    std::string target;
    bool cross_origin{false};
};

struct RedirectEval {
    std::optional<RedirectPlan> plan;
    bool limit_reached{false};
};

/// Pure redirect decision: 307/308 preserve method/body; 301/302/303 use GET.
/// Cross-origin hops remove authentication/cookies; TLS downgrades and cross-origin
/// 307/308 hops carrying a body are refused.
[[nodiscard]] RedirectEval evaluate_redirect(int status, const std::multimap<std::string, std::string>& headers,
                                             int redirect_count, const Options& options, const Request& current,
                                             const support::Uri& current_uri);

}  // namespace http

#endif  // YADDNSC_INFRASTRUCTURE_HTTP_DETAIL_REDIRECT_H
