#include "fqdn.h"

#include <string>
#include <string_view>

namespace domain {

std::string make_fqdn(std::string_view domain, std::string_view subdomain) {
    if (subdomain.empty() || subdomain == "@") {
        return std::string(domain);
    }
    std::string fqdn;
    fqdn.reserve(subdomain.size() + 1 + domain.size());
    fqdn.append(subdomain);
    fqdn.push_back('.');
    fqdn.append(domain);
    return fqdn;
}

}  // namespace domain
