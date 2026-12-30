#pragma once

#include "typed_ai/json.hpp"

namespace duckdb {
namespace typed_ai {

//! typed_fill's third argument, {name: 'DATE', kind: ['a', 'b'], ..}, as the struct type it describes. A text names a
//! SQL type, a list names the only values allowed, and a struct nests.
LogicalType ReadFields(ClientContext &context, const Value &signature);

//! One line per field for the prompt. Some servers use the schema only to restrict output, so the model must be told.
string FieldLines(const LogicalType &fields);

//! The JSON schema for these fields. Every field may be null, so the model can say it does not know.
yyjson_mut_val *FieldsSchema(JsonWriter &w, const LogicalType &fields);

//! The model's JSON as a value of exactly this type. Throws, naming the field, when anything does not fit.
Value ReadFilled(const string &json, const LogicalType &fields);

//! Two readings of a row agree when these are equal: numbers, dates and choices must match exactly; words may differ in
//! case, spaces and punctuation, and lists in order.
string Essence(const Value &value);

//! How many values a reading holds, not counting NULLs.
idx_t CountFilled(const Value &value);

} // namespace typed_ai
} // namespace duckdb
