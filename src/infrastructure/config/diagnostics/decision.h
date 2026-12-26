#ifndef YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_DECISION_H
#define YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_DECISION_H

#include <string>
#include <vector>

#include "infrastructure/config/diagnostics/types.h"

namespace config::diagnostic {

struct SchemaFacts {
    Expectation expected;
    std::vector<std::string> member_names;
};

struct InputFacts {
    bool empty{false};
    bool at_end{false};
};

enum class Reason {
    CODE,
    EMPTY,
    END,
    MISSING_COLON,
    QUOTED_KEY,
    MALFORMED_STRING,
    MALFORMED_SCALAR,
    MISSING_VALUE,
    UNEXPECTED_TOKEN,
    UNKNOWN_KEY,
    EXPECTED_TYPE,
    EXPECTED_CONSTANT,
    ARRAY_SEPARATOR_OR_CLOSE,
    OBJECT_SEPARATOR_OR_CLOSE
};
enum class Framing { NONE, INVALID_JSON, READ_FAILURE };

enum class Route {
    FILE,
    EMPTY,
    END,
    MISSING_VALUE,
    UNEXPECTED_TOKEN,
    CONTAINER_BOUNDARY,
    FALLBACK,
    MEMBER_NAMES,
    EXPECTATION
};

struct Diagnosis {
    Site site{};
    /// Resolved reporting position and path (kept separate from `site` so the
    /// raw scanner observations remain immutable).
    Path path{};
    std::size_t line{1};
    std::size_t column{1};
    ParseFailure failure{};
    Reason reason{Reason::CODE};
    Framing framing{Framing::NONE};
    bool show_position{true};
    bool append_location{false};
    bool show_actual_kind{false};
    Expectation expected;
    std::vector<std::string> candidates;
    std::string suggestion;
};

enum class SchemaNeed { NONE, EXPECTATION, MEMBER_NAMES };

/// Fact collection requirements share the final decision's classification policy.
/// File errors and empty input do not require scanning; a default Site suffices.
[[nodiscard]] bool needs_location(const ParseFailure& failure, InputFacts input) noexcept;

/// Classify the diagnostic route once; reuse the result for both schema lookup
/// and final decision construction.
[[nodiscard]] Route classify_route(const ParseFailure& failure, const Site& site, InputFacts input) noexcept;

[[nodiscard]] SchemaNeed schema_need(Route route) noexcept;
[[nodiscard]] SchemaNeed schema_need(const ParseFailure& failure, const Site& site, InputFacts input) noexcept;

/// Central priority policy: file errors, empty input, malformed tokens, missing
/// values, unexpected tokens, EOF/syntax, schema explanations, then code fallback.
/// All arguments/results are value facts.
[[nodiscard]] Diagnosis decide_for_route(const ParseFailure& failure, const Site& site, Route route,
                                         const SchemaFacts& schema);
[[nodiscard]] Diagnosis decide(const ParseFailure& failure, const Site& site, InputFacts input,
                               const SchemaFacts& schema);

}  // namespace config::diagnostic

#endif  // YADDNSC_INFRASTRUCTURE_CONFIG_DIAGNOSTICS_DECISION_H
