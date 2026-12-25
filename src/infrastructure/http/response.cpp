//
// http — Response accessors implementation.
//

#include <optional>
#include <string_view>

#include <yaddnsc/util/string_util.hpp>

#include "infrastructure/http/types.h"

namespace http {

std::optional<std::string_view> Response::first_header(const std::string_view name) const noexcept {
    for (const auto& [header_name, value] : headers_) {
        if (yaddnsc::util::iequals(header_name, name)) {
            return value;
        }
    }
    return std::nullopt;
}

}  // namespace http
