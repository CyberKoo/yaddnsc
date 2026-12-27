#include "redirect.h"

#include <cstdint>
#include <expected>
#include <string_view>
#include <utility>

#include <yaddnsc/util/string_util.hpp>

#include "infrastructure/http/detail/wire_request.h"
#include "support/uri/uri.h"

namespace http {
namespace {

[[nodiscard]] bool is_redirect_status(int status) noexcept {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

[[nodiscard]] bool is_auth_header(const std::string_view name) noexcept {
    return yaddnsc::util::iequals(name, "Authorization") || yaddnsc::util::iequals(name, "Cookie") ||
           yaddnsc::util::iequals(name, "Proxy-Authorization");
}

}  // namespace

RedirectEval evaluate_redirect(const int status, const std::multimap<std::string, std::string>& headers,
                               const int redirect_count, const Options& options, const Request& current,
                               const support::Uri& current_uri) {
    if (!is_redirect_status(status)) {
        return {};
    }
    std::string_view location;
    for (const auto& [name, value] : headers) {
        if (yaddnsc::util::iequals(name, "location")) {
            location = value;
            break;
        }
    }
    if (location.empty() || !options.follow_redirects) {
        return {};
    }
    if (redirect_count >= options.max_redirects) {
        return {.plan = std::nullopt, .limit_reached = true};
    }
    location = yaddnsc::util::trim(location);
    if (location.empty()) {
        return {};
    }
    auto resolved = current_uri.resolve(location);
    if (!resolved || (resolved->get_schema() != "http" && resolved->get_schema() != "https") ||
        (current_uri.get_schema() == "https" && resolved->get_schema() == "http")) {
        return {};
    }
    const std::uint16_t port = effective_port(*resolved);
    const std::uint16_t current_port = effective_port(current_uri);
    const bool cross_origin = resolved->get_schema() != current_uri.get_schema() ||
                              resolved->get_host() != current_uri.get_host() || port != current_port;
    const bool preserve_body = status == 307 || status == 308;
    if (preserve_body && cross_origin && current.body.has_value()) {
        return {};
    }

    Request next;
    next.method = preserve_body ? current.method : Method::GET;
    next.replay_safe = current.replay_safe;
    if (preserve_body) {
        next.body = current.body;
        next.content_type = current.content_type;
    }
    if (cross_origin) {
        for (const auto& [name, value] : current.headers) {
            if (!is_auth_header(name)) {
                next.headers.emplace(name, value);
            }
        }
    } else {
        next.headers = current.headers;
    }

    std::string target = resolved->target();
    Origin origin{
        .scheme = std::string(resolved->get_schema()),
        .host = std::string(resolved->get_host()),
        .port = port,
    };
    return {.plan = RedirectPlan{
                .next = std::move(next),
                .uri = std::move(*resolved),
                .origin = std::move(origin),
                .target = std::move(target),
                .cross_origin = cross_origin,
            }};
}

}  // namespace http
