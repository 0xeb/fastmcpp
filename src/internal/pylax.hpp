#pragma once
// Value validation in pydantic's lax mode: the coercions a model field or a
// validate_call parameter applies ("7" -> 7, "yes" -> True, 7.0 -> 7), the
// constraint checks, and the error types and messages pydantic reports.

#include "fastmcpp/types.hpp"
#include "pyjson.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace fastmcpp::internal::pylax
{

using OJ = pyjson::OrderedJson;

/// One failed check: pydantic's error type and message.
struct Issue
{
    std::string type;
    std::string msg;
};

/// A validated value, or why the input was rejected.
using Result = std::variant<OJ, Issue>;

/// Field constraints, as given in the schema or the Field() call.
struct Constraints
{
    std::optional<std::size_t> min_length;
    std::optional<std::size_t> max_length;
    /// Numeric bounds, as given (an integer bound reads as one in messages).
    std::optional<Json> gt, ge, lt, le, multiple_of;
    std::optional<std::string> pattern;
};

OJ to_oj(const Json& value);

/// Characters (code points) in UTF-8 @p text.
std::size_t char_count(const std::string& text);

/// "1 item", "2 items".
std::string plural(std::size_t n, const char* word);

/// A number as constraint messages show it.
std::string format_bound(const Json& bound);

/// Python `==` between JSON scalars (True == 1 == 1.0).
bool py_equal(const Json& a, const Json& b);

Result validate_string(const Json& v);
Result validate_int(const Json& v);
Result validate_float(const Json& v);
Result validate_bool(const Json& v);
Result validate_date(const Json& v);
Result validate_time(const Json& v);
Result validate_datetime(const Json& v);

/// `Literal[...]`: strict per type, with Python's cross-type equality for
/// numbers and booleans.
Result validate_literal(const std::vector<Json>& choices, const Json& v);

/// Numeric bounds and multiple_of on a validated number.
std::optional<Issue> check_numeric(bool int_field, const Constraints& f, const OJ& value);

/// Length and pattern checks on a validated string; a @p secret string
/// reports lengths as `SecretStr` does.
std::optional<Issue> check_string(bool secret, const Constraints& f, const std::string& s);

/// How validate_object() treats an object's keys.
enum class SchemaMode
{
    /// A function call (`validate_call`): a missing parameter is "Missing
    /// required argument", an undeclared key "Unexpected keyword argument".
    Call,
    /// A model (`model_validate`): a missing field is "Field required" and
    /// undeclared keys are dropped unless the schema allows or forbids them.
    Model,
};

/// Validate @p data against the object JSON Schema @p schema, coercing as
/// pydantic's lax mode does and filling defaults. Properties are checked in
/// schema order, so the first error is the one pydantic reports first.
/// Supports type, anyOf/oneOf (nullable or not), allOf of one, enum, const,
/// $ref into $defs, items, numeric bounds, lengths, pattern and the date/time
/// formats; anything else is accepted as is.
/// @returns The validated object, or the errors.
std::variant<Json, std::vector<pyjson::LineError>>
validate_object(const OJ& schema, const Json& data, SchemaMode mode);

/// The JSON value of a decoded one (big integers become numbers).
Json to_json(const OJ& value);

} // namespace fastmcpp::internal::pylax
