#include "decision.h"

#include <utility>

#include "infrastructure/config/diagnostics/suggestion.h"

namespace config::diagnostic {
namespace {
/// Whether the code means the text itself is not well-formed JSON.
[[nodiscard]] bool is_syntax_error(ErrorKind code) noexcept {
    switch (code) {
        case ErrorKind::EXPECTED_COMMA:
        case ErrorKind::EXPECTED_COLON:
        case ErrorKind::UNEXPECTED_END:
        case ErrorKind::SYNTAX:
        case ErrorKind::NUMBER:
        case ErrorKind::INVALID_ESCAPE:
        case ErrorKind::INCOMPLETE_UNICODE:
        case ErrorKind::INVALID_UNICODE:
        case ErrorKind::EMPTY:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] bool is_file_error(ErrorKind code) noexcept {
    return code == ErrorKind::FILE_OPEN || code == ErrorKind::FILE_CLOSE || code == ErrorKind::FILE_INCLUDE ||
           code == ErrorKind::FILE_EXTENSION;
}

void use_code_fallback(Diagnosis& diagnosis) {
    const auto& site = diagnosis.site;
    const auto code = diagnosis.failure.kind;
    diagnosis.framing = Framing::INVALID_JSON;
    if (code == ErrorKind::EXPECTED_COLON && site.at_key) {
        diagnosis.reason = Reason::MISSING_COLON;
    } else if (code == ErrorKind::EXPECTED_QUOTE && site.at_key) {
        diagnosis.reason = Reason::QUOTED_KEY;
    } else if (site.malformed_string) {
        diagnosis.reason = Reason::MALFORMED_STRING;
    } else if (site.malformed_scalar) {
        diagnosis.reason = Reason::MALFORMED_SCALAR;
    } else {
        diagnosis.reason = Reason::CODE;
        diagnosis.framing = is_syntax_error(code) ? Framing::INVALID_JSON : Framing::READ_FAILURE;
        diagnosis.append_location = !diagnosis.path.empty();
    }
}

[[nodiscard]] bool use_expectation(Diagnosis& diagnosis, Expectation expected) {
    const auto& site = diagnosis.site;

    if (diagnosis.failure.kind != ErrorKind::ENUM && site.kind == expected.type) {
        expected.values.clear();
    }
    if (expected.type == JsonKind::STRING && !expected.values.empty()) {
        diagnosis.reason = Reason::EXPECTED_CONSTANT;
        diagnosis.show_actual_kind = site.kind != JsonKind::STRING;
    } else {
        const bool same =
            site.kind == expected.type || (expected.type == JsonKind::INTEGER && site.kind == JsonKind::NUMBER);
        if (expected.type == JsonKind::NONE || same || (site.kind == JsonKind::NULL_VALUE && expected.nullable)) {
            return false;
        }
        diagnosis.reason = Reason::EXPECTED_TYPE;
        diagnosis.show_actual_kind = true;
    }
    diagnosis.expected = std::move(expected);
    return true;
}

}  // namespace

bool needs_location(const ParseFailure& failure, InputFacts input) noexcept {
    return !is_file_error(failure.kind) && !input.empty;
}

Route classify_route(const ParseFailure& failure, const Site& site, InputFacts input) noexcept {
    const auto code = failure.kind;
    if (is_file_error(code)) {
        return Route::FILE;
    }
    if (input.empty) {
        return Route::EMPTY;
    }
    if (site.malformed_string || site.malformed_scalar) {
        return Route::FALLBACK;
    }
    // A separator or closing bracket where a value is required is unconditional
    // syntax damage, independent of the reader's error code or the target type.
    if (site.missing_value.container != JsonKind::NONE) {
        return Route::MISSING_VALUE;
    }
    // A token that can never start a JSON value at a value position is
    // unconditional syntax damage, whatever the reader expected there.
    if (!site.at_key && !site.malformed_scalar && site.kind == JsonKind::UNEXPECTED) {
        return Route::UNEXPECTED_TOKEN;
    }
    // Bracket codes are ambiguous: typed readers also use them after a value.
    // Lexical completion alone must not override a type or enum rejection.
    if ((code == ErrorKind::EXPECTED_BRACKET || code == ErrorKind::EXPECTED_BRACE ||
         code == ErrorKind::UNEXPECTED_END) &&
        (site.after_value.kind == JsonKind::ARRAY || site.after_value.kind == JsonKind::OBJECT)) {
        return Route::CONTAINER_BOUNDARY;
    }
    if (input.at_end && site.kind == JsonKind::NONE &&
        (is_syntax_error(code) || code == ErrorKind::EXPECTED_QUOTE || code == ErrorKind::EXPECTED_BRACE ||
         code == ErrorKind::EXPECTED_BRACKET)) {
        return Route::END;
    }
    if (is_syntax_error(code) && !(code == ErrorKind::NUMBER && site.kind != JsonKind::NUMBER) &&
        !(code == ErrorKind::SYNTAX && site.kind != JsonKind::NONE && site.kind != JsonKind::UNEXPECTED &&
          !site.at_key)) {
        return input.at_end && code == ErrorKind::UNEXPECTED_END ? Route::END : Route::FALLBACK;
    }
    if (code == ErrorKind::UNKNOWN_KEY) {
        return Route::MEMBER_NAMES;
    }
    if (site.at_key || site.kind == JsonKind::NONE || site.kind == JsonKind::UNEXPECTED) {
        return Route::FALLBACK;
    }
    return Route::EXPECTATION;
}

SchemaNeed schema_need(const Route route) noexcept {
    switch (route) {
        case Route::MEMBER_NAMES:
            return SchemaNeed::MEMBER_NAMES;
        case Route::EXPECTATION:
            return SchemaNeed::EXPECTATION;
        default:
            return SchemaNeed::NONE;
    }
}

SchemaNeed schema_need(const ParseFailure& failure, const Site& site, InputFacts input) noexcept {
    return schema_need(classify_route(failure, site, input));
}

Diagnosis decide_for_route(ParseFailure failure, Site site, const Route route, SchemaFacts schema) {
    Diagnosis diagnosis;
    diagnosis.site = std::move(site);
    diagnosis.line = diagnosis.site.line;
    diagnosis.column = diagnosis.site.column;
    diagnosis.failure = std::move(failure);
    switch (route) {
        case Route::FILE:
            diagnosis.path = diagnosis.site.path;
            diagnosis.show_position = false;
            break;
        case Route::EMPTY:
            diagnosis.path = diagnosis.site.path;
            diagnosis.reason = Reason::EMPTY;
            break;
        case Route::END:
            diagnosis.path = diagnosis.site.path;
            diagnosis.reason = Reason::END;
            break;
        case Route::MISSING_VALUE:
            diagnosis.reason = Reason::MISSING_VALUE;
            diagnosis.framing = Framing::INVALID_JSON;
            diagnosis.path = diagnosis.site.missing_value.path;
            diagnosis.line = diagnosis.site.missing_value.line;
            diagnosis.column = diagnosis.site.missing_value.column;
            diagnosis.append_location = !diagnosis.path.empty();
            break;
        case Route::UNEXPECTED_TOKEN:
            diagnosis.path = diagnosis.site.path;
            diagnosis.reason = Reason::UNEXPECTED_TOKEN;
            diagnosis.framing = Framing::INVALID_JSON;
            diagnosis.append_location = !diagnosis.path.empty();
            break;
        case Route::CONTAINER_BOUNDARY:
            diagnosis.reason = diagnosis.site.after_value.kind == JsonKind::ARRAY ? Reason::ARRAY_SEPARATOR_OR_CLOSE
                                                                                  : Reason::OBJECT_SEPARATOR_OR_CLOSE;
            diagnosis.framing = Framing::INVALID_JSON;
            diagnosis.path = diagnosis.site.after_value.path;
            diagnosis.line = diagnosis.site.after_value.line;
            diagnosis.column = diagnosis.site.after_value.column;
            diagnosis.append_location = !diagnosis.path.empty();
            break;
        case Route::FALLBACK:
            diagnosis.path = diagnosis.site.path;
            use_code_fallback(diagnosis);
            break;
        case Route::MEMBER_NAMES:
            diagnosis.path = diagnosis.site.path;
            diagnosis.reason = Reason::UNKNOWN_KEY;
            diagnosis.candidates = std::move(schema.member_names);
            diagnosis.suggestion = closest_key(diagnosis.site.key, diagnosis.candidates);
            break;
        case Route::EXPECTATION:
            diagnosis.path = diagnosis.site.path;
            if (!use_expectation(diagnosis, std::move(schema.expected))) {
                use_code_fallback(diagnosis);
            }
            break;
    }
    return diagnosis;
}

Diagnosis decide(ParseFailure failure, Site site, InputFacts input, SchemaFacts schema) {
    const auto route = classify_route(failure, site, input);
    return decide_for_route(std::move(failure), std::move(site), route, std::move(schema));
}

}  // namespace config::diagnostic
