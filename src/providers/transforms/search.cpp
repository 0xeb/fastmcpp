#include "../../internal/pyjson.hpp"
#include "../../internal/pystr.hpp"
#include "fastmcpp/providers/transforms/search/base.hpp"

#include <algorithm>
#include <set>

namespace fastmcpp::providers::transforms::search
{

namespace
{

Json wire_output_schema(const Json& schema)
{
    if (schema.is_null() || (schema.is_object() && schema.empty()))
        return Json();
    if (schema.is_object() && schema.value("type", std::string()) == "object")
        return schema;
    return Json{{"properties", Json{{"result", schema}}},
                {"required", Json::array({"result"})},
                {"type", "object"},
                {"x-fastmcp-wrap-result", true}};
}

// json.dumps(value) as Python writes it.
std::string dump(const Json& value)
{
    return internal::pyjson::dumps(internal::pyjson::OrderedJson::parse(value.dump()));
}

std::string schema_type(const Json& schema);

std::string union_type(const Json& branches)
{
    std::vector<std::string> types;
    for (const auto& branch : branches)
    {
        std::string t = schema_type(branch);
        if (std::find(types.begin(), types.end(), t) == types.end())
            types.push_back(t);
    }
    auto join = [](const std::vector<std::string>& parts)
    {
        std::string out;
        for (std::size_t i = 0; i < parts.size(); ++i)
            out += (i ? " | " : "") + parts[i];
        return out;
    };
    if (std::find(types.begin(), types.end(), "null") == types.end())
        return types.empty() ? "any" : join(types);
    std::vector<std::string> non_null;
    for (const auto& t : types)
        if (t != "null")
            non_null.push_back(t);
    if (non_null.empty())
        return "null";
    return join(non_null) + "?";
}

std::string schema_type(const Json& schema)
{
    if (!schema.is_object())
        return "any";
    if (schema.contains("type") && schema["type"].is_string() &&
        !schema["type"].get<std::string>().empty())
    {
        const std::string t = schema["type"].get<std::string>();
        if (t == "array")
            return schema_type(schema.contains("items") ? schema["items"] : Json()) + "[]";
        return t;
    }
    if (schema.contains("$ref"))
        return "object";
    if (schema.contains("anyOf") && schema["anyOf"].is_array())
        return union_type(schema["anyOf"]);
    if (schema.contains("oneOf") && schema["oneOf"].is_array())
        return union_type(schema["oneOf"]);
    if (schema.contains("allOf"))
        return "object";
    return schema.contains("properties") ? "object" : "any";
}

constexpr std::size_t kNestedFieldLimit = 16;

const Json* resolve_ref(const Json* schema, const Json& defs)
{
    if (schema && schema->is_object() && schema->contains("$ref") && (*schema)["$ref"].is_string())
    {
        const std::string ref = (*schema)["$ref"].get<std::string>();
        const std::string prefix = "#/$defs/";
        if (ref.compare(0, prefix.size(), prefix) == 0)
        {
            auto it = defs.find(ref.substr(prefix.size()));
            if (it != defs.end())
                return &*it;
        }
    }
    return schema;
}

std::vector<std::string> object_fields(const Json& schema, const Json& defs)
{
    std::set<const Json*> seen;
    std::vector<std::string> fields;
    auto add = [&](const std::string& name)
    {
        if (std::find(fields.begin(), fields.end(), name) == fields.end())
            fields.push_back(name);
    };
    std::vector<std::pair<const Json*, bool>> pending{{&schema, false}};
    while (!pending.empty())
    {
        auto [node, expanded] = pending.back();
        pending.pop_back();
        if (expanded)
        {
            if (node->contains("properties") && (*node)["properties"].is_object())
                for (const auto& [name, _] : (*node)["properties"].items())
                    add(name);
            continue;
        }
        node = resolve_ref(node, defs);
        if (!node || !node->is_object() || !seen.insert(node).second)
            continue;
        if (node->value("type", Json()) == "array")
        {
            if (node->contains("items"))
                pending.emplace_back(&(*node)["items"], false);
            continue;
        }
        pending.emplace_back(node, true);
        for (const char* key : {"allOf", "oneOf", "anyOf"})
            if (node->contains(key) && (*node)[key].is_array())
            {
                const auto& branches = (*node)[key];
                for (auto it = branches.rbegin(); it != branches.rend(); ++it)
                    pending.emplace_back(&*it, false);
            }
    }
    return fields;
}

std::string nested_fields(const Json& field, const Json& defs)
{
    auto fields = object_fields(field, defs);
    if (fields.empty())
        return "";
    std::string out = ": ";
    const std::size_t shown = std::min(fields.size(), kNestedFieldLimit);
    for (std::size_t i = 0; i < shown; ++i)
        out += (i ? ", `" : "`") + fields[i] + "`";
    if (fields.size() > shown)
        out += ", +" + std::to_string(fields.size() - shown) + " more";
    return out;
}

std::optional<std::vector<Json>> enum_values(const Json& schema)
{
    if (!schema.is_object())
        return std::nullopt;
    if (schema.contains("const"))
        return std::vector<Json>{schema["const"]};
    if (schema.contains("enum") && schema["enum"].is_array())
        return std::vector<Json>(schema["enum"].begin(), schema["enum"].end());
    return std::nullopt;
}

std::optional<std::vector<Json>> union_enum_values(const Json& variants)
{
    if (!variants.is_array())
        return std::nullopt;
    std::vector<Json> values;
    for (const auto& variant : variants)
    {
        if (variant.is_object() && variant.value("type", Json()) == "null")
            continue;
        auto branch = enum_values(variant);
        if (!branch)
            return std::nullopt;
        for (const auto& v : *branch)
            if (std::find(values.begin(), values.end(), v) == values.end())
                values.push_back(v);
    }
    if (values.empty())
        return std::nullopt;
    return values;
}

std::string render_param(const std::string& name, const Json& field, bool required)
{
    std::vector<std::string> qualifiers{schema_type(field)};
    if (field.is_object())
    {
        auto values = enum_values(field);
        if (!values && field.contains("anyOf"))
            values = union_enum_values(field["anyOf"]);
        if (values && !values->empty() && values->size() <= 8)
        {
            std::string joined;
            for (std::size_t i = 0; i < values->size(); ++i)
                joined += (i ? "/" : "") + dump((*values)[i]);
            qualifiers.push_back("one of " + joined);
        }
        if (field.contains("default") && !field["default"].is_null())
            qualifiers.push_back("default " + dump(field["default"]));
    }
    if (required)
        qualifiers.push_back("required");
    std::string out = "`" + name + "` (";
    for (std::size_t i = 0; i < qualifiers.size(); ++i)
        out += (i ? ", " : "") + qualifiers[i];
    return out + ")";
}

std::vector<std::string> schema_section(const Json& schema, const std::string& title)
{
    std::vector<std::string> lines{"**" + title + "**"};
    if (!schema.is_object())
    {
        lines.push_back("- `value` (any)");
        return lines;
    }
    if (!schema.contains("properties"))
    {
        lines.push_back("- `value` (" + schema_type(schema) + ")");
        return lines;
    }
    const Json& props = schema["properties"];
    if (!props.is_object() || props.empty())
    {
        lines.push_back("*(no parameters)*");
        return lines;
    }
    std::set<std::string> required;
    if (schema.contains("required") && schema["required"].is_array())
        for (const auto& r : schema["required"])
            if (r.is_string())
                required.insert(r.get<std::string>());
    const Json defs =
        schema.contains("$defs") && schema["$defs"].is_object() ? schema["$defs"] : Json::object();
    for (const auto& [name, field] : props.items())
        lines.push_back("- " + render_param(name, field, required.count(name) > 0) +
                        nested_fields(field, defs));
    return lines;
}

std::string strip(const std::string& text)
{
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return "";
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

} // namespace

Json tool_listing_entry(const tools::Tool& tool)
{
    Json entry = {{"name", tool.name()}};
    std::optional<std::string> title = tool.title();
    if (!title || title->empty())
    {
        const auto annotations = tool.annotations();
        if (annotations && annotations->is_object() && annotations->contains("title") &&
            (*annotations)["title"].is_string())
            title = (*annotations)["title"].get<std::string>();
    }
    entry["title"] =
        title && !title->empty() ? *title : internal::pystr::default_tool_title(tool.name());
    if (tool.description() && !tool.description()->empty())
        entry["description"] = *tool.description();
    entry["inputSchema"] = tool.input_schema();
    if (auto out = wire_output_schema(tool.output_schema()); !out.is_null())
        entry["outputSchema"] = std::move(out);
    if (tool.annotations() && tool.annotations()->is_object() && !tool.annotations()->empty())
        entry["annotations"] = *tool.annotations();
    Json meta = tool.meta() && tool.meta()->is_object() ? *tool.meta() : Json::object();
    Json fastmcp =
        meta.contains("fastmcp") && meta["fastmcp"].is_object() ? meta["fastmcp"] : Json::object();
    std::vector<std::string> tags = tool.tags();
    std::sort(tags.begin(), tags.end());
    tags.erase(std::unique(tags.begin(), tags.end()), tags.end());
    fastmcp["tags"] = tags;
    if (tool.version())
        fastmcp["version"] = *tool.version();
    meta["fastmcp"] = std::move(fastmcp);
    if (tool.app() && !tool.app()->empty())
        meta["ui"] = *tool.app();
    entry["_meta"] = std::move(meta);
    return entry;
}

namespace
{
// A listing entry as compact JSON, its members in the order MCP's Tool model has them.
std::string entry_text(const Json& entry)
{
    if (!entry.is_object())
        return entry.dump();
    static const char* const kOrder[] = {"name",        "title",       "description",
                                         "inputSchema", "execution",   "outputSchema",
                                         "icons",       "annotations", "_meta"};
    std::string out = "{";
    std::set<std::string> written;
    auto write = [&](const std::string& key, const Json& value)
    {
        if (written.size())
            out += ",";
        written.insert(key);
        out += Json(key).dump() + ":" + value.dump();
    };
    for (const char* key : kOrder)
        if (entry.contains(key))
            write(key, entry[key]);
    for (const auto& [key, value] : entry.items())
        if (!written.count(key))
            write(key, value);
    return out + "}";
}
} // namespace

Json search_tool_result(const Json& serialized)
{
    Json content = Json::array();
    if (serialized.is_string())
        content.push_back(Json{{"type", "text"}, {"text", serialized.get<std::string>()}});
    else if (serialized.is_array())
    {
        if (!serialized.empty())
        {
            std::string text = "[";
            for (std::size_t i = 0; i < serialized.size(); ++i)
                text += (i ? "," : "") + entry_text(serialized[i]);
            content.push_back(Json{{"type", "text"}, {"text", text + "]"}});
        }
    }
    else
        content.push_back(Json{{"type", "text"}, {"text", serialized.dump()}});
    return Json{{"content", std::move(content)},
                {"structuredContent", Json{{"result", serialized}}},
                {"isError", false}};
}

Json serialize_tools_for_output_json(const std::vector<tools::Tool>& tools)
{
    Json result = Json::array();
    for (const auto& tool : tools)
        result.push_back(tool_listing_entry(tool));
    return result;
}

std::string serialize_tools_for_output_markdown(const std::vector<tools::Tool>& tools)
{
    if (tools.empty())
        return "No tools matched the query.";
    std::string out;
    for (std::size_t i = 0; i < tools.size(); ++i)
    {
        const auto& tool = tools[i];
        std::vector<std::string> lines{"### " + tool.name()};
        if (tool.description() && !tool.description()->empty())
        {
            lines.push_back("");
            lines.push_back(strip(*tool.description()));
        }
        lines.push_back("");
        for (auto& line : schema_section(tool.input_schema(), "Parameters"))
            lines.push_back(std::move(line));
        const Json out_schema = wire_output_schema(tool.output_schema());
        if (!out_schema.is_null())
        {
            lines.push_back("");
            for (auto& line : schema_section(out_schema, "Returns"))
                lines.push_back(std::move(line));
        }
        if (i)
            out += "\n\n";
        for (std::size_t j = 0; j < lines.size(); ++j)
            out += (j ? "\n" : "") + lines[j];
    }
    return out;
}

} // namespace fastmcpp::providers::transforms::search
