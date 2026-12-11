#pragma once

// Minimal JSON-schema validation for task outputs.
//
// This is deliberately not a full JSON Schema implementation. It covers the
// subset used by agent protocols: type, required, properties, items, enum and
// additionalProperties=false. A task may carry any schema in Task.output_schema;
// the runtime validates the model's final answer against it without knowing
// what the schema means.

#include "contract.h"

#include <string>

namespace core {

// Extract the first complete JSON value from a model answer. Tolerates
// ```json fences and leading/trailing prose.
bool extract_json(const std::string & text, nlohmann::json & out, std::string & err);

// Validate a value against the supported schema subset.
bool validate_json(const nlohmann::json & value, const nlohmann::json & schema,
                   std::string & err);

// Parse a model answer and validate it. On failure `out` is discarded and err
// describes the problem so a caller can retry with the error appended.
bool parse_structured_output(const std::string & text, const nlohmann::json & schema,
                             nlohmann::json & out, std::string & err);

} // namespace core
