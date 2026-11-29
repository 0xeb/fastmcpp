#include "builtin.hpp"

#include "../internal/pyjson.hpp"
#include "fastmcpp/exceptions.hpp"

namespace fastmcpp::apps::detail
{

namespace pyjson = internal::pyjson;

Json strip_server_meta(const Json& args)
{
    if (!args.is_object() || !args.contains("_meta"))
        return args;
    Json out = args;
    out.erase("_meta");
    return out;
}
Json validate_call(const std::string& tool, const Json& raw, std::initializer_list<Param> params)
{
    const Json args = strip_server_meta(raw.is_null() ? Json::object() : raw);
    std::vector<pyjson::LineError> errors;
    const pyjson::OrderedJson input = pyjson::OrderedJson::parse(args.dump());
    for (const auto& p : params)
    {
        auto it = args.find(p.name);
        if (it == args.end())
        {
            if (p.required)
                errors.push_back({p.name, "missing_argument", "Missing required argument", input});
            continue;
        }
        const Json& v = *it;
        const pyjson::OrderedJson value = pyjson::OrderedJson::parse(v.dump());
        switch (p.kind)
        {
        case Param::Kind::Str:
        case Param::Kind::OptStr:
            if (!v.is_string() && !(p.kind == Param::Kind::OptStr && v.is_null()))
                errors.push_back({p.name, "string_type", "Input should be a valid string", value});
            break;
        case Param::Kind::StrList:
        case Param::Kind::DictList:
            if (!v.is_array())
            {
                errors.push_back({p.name, "list_type", "Input should be a valid list", value});
                break;
            }
            for (std::size_t i = 0; i < v.size(); ++i)
            {
                const auto& item = v[i];
                const pyjson::OrderedJson item_value = pyjson::OrderedJson::parse(item.dump());
                const std::string loc = std::string(p.name) + "." + std::to_string(i);
                if (p.kind == Param::Kind::StrList && !item.is_string())
                    errors.push_back(
                        {loc, "string_type", "Input should be a valid string", item_value});
                if (p.kind == Param::Kind::DictList && !item.is_object())
                    errors.push_back(
                        {loc, "dict_type", "Input should be a valid dictionary", item_value});
            }
            break;
        case Param::Kind::OptDict:
            if (!v.is_object() && !v.is_null())
                errors.push_back(
                    {p.name, "dict_type", "Input should be a valid dictionary", value});
            break;
        }
    }
    for (const auto& [key, value] : args.items())
    {
        bool known = false;
        for (const auto& p : params)
            known = known || key == p.name;
        if (!known)
            errors.push_back({key, "unexpected_keyword_argument", "Unexpected keyword argument",
                              pyjson::OrderedJson::parse(value.dump())});
    }
    if (!errors.empty())
        throw ValidationError(pyjson::validation_error_str("call[" + tool + "]", errors));
    return args;
}

std::optional<std::string> opt_string(const Json& args, const char* key)
{
    auto it = args.find(key);
    if (it == args.end() || !it->is_string())
        return std::nullopt;
    return it->get<std::string>();
}

std::string or_default(const std::optional<std::string>& value, const std::string& fallback)
{
    return value && !value->empty() ? *value : fallback;
}

Json nullable_string(const char* description)
{
    return Json{{"anyOf", Json::array({Json{{"type", "string"}}, Json{{"type", "null"}}})},
                {"default", nullptr},
                {"description", description}};
}

Json object_schema(Json properties, std::vector<std::string> required)
{
    Json schema = {
        {"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)}};
    if (!required.empty())
        schema["required"] = required;
    return schema;
}

Json nullable_dict(const char* description)
{
    Json schema = {{"anyOf", Json::array({Json{{"additionalProperties", true}, {"type", "object"}},
                                          Json{{"type", "null"}}})},
                   {"default", nullptr}};
    if (description)
        schema["description"] = description;
    return schema;
}

} // namespace fastmcpp::apps::detail