#include "parse_diagnostic.h"

#include <utility>
#include <vector>

#include "infrastructure/config/diagnostics/decision.h"
#include "infrastructure/config/diagnostics/locator.h"
#include "infrastructure/config/diagnostics/renderer.h"
#include "infrastructure/config/diagnostics/schema.h"
#include "infrastructure/config/diagnostics/types.h"

namespace config::diagnostic {

std::string describe_parse_error(const std::string_view config_path, std::string_view buffer, std::size_t error_offset,
                                 const ParseFailure& failure) {
    const InputFacts input{.empty = buffer.empty(), .at_end = error_offset >= buffer.size()};
    auto site = needs_location(failure, input) ? locate(buffer, error_offset, scan_policy(failure)) : Site{};
    const auto route = classify_route(failure, site, input);
    SchemaFacts schema;
    switch (schema_need(route)) {
        case SchemaNeed::NONE:
            break;
        case SchemaNeed::EXPECTATION:
            schema.expected = expectation_for(site.path);
            break;
        case SchemaNeed::MEMBER_NAMES:
            schema.member_names = member_names_for(site.parent_path);
            break;
    }
    const auto diagnosis = decide_for_route(failure, std::move(site), route, std::move(schema));
    return render(config_path, diagnosis);
}

}  // namespace config::diagnostic
