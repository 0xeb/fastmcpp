#pragma once
// Helpers shared by the built-in apps: call-argument validation with the
// reference's error text, and the schema fragments their tools declare.

#include "fastmcpp/types.hpp"

#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

namespace fastmcpp::apps::detail
{

/// A parameter of a built-in tool, validated as a function call is.
struct Param
{
    enum class Kind
    {
        Str,
        OptStr,
        StrList,
        DictList,
        OptDict,
    };
    const char* name;
    Kind kind;
    bool required;
};

/// @p args without the server's `_meta`.
Json strip_server_meta(const Json& args);

/// Validate @p raw against @p params; returns the arguments without the
/// server's `_meta`.
/// @throws ValidationError with the call's validation error text.
Json validate_call(const std::string& tool, const Json& raw, std::initializer_list<Param> params);

/// The string argument @p key; nullopt when absent or not a string.
std::optional<std::string> opt_string(const Json& args, const char* key);

/// `value or fallback`: an empty string is falsy.
std::string or_default(const std::optional<std::string>& value, const std::string& fallback);

/// `str | None = None` with a description.
Json nullable_string(const char* description);

/// `dict | None = None`, optionally with a description.
Json nullable_dict(const char* description = nullptr);

/// A closed object schema.
Json object_schema(Json properties, std::vector<std::string> required = {});

} // namespace fastmcpp::apps::detail
