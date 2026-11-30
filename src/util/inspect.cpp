#include "fastmcpp/util/inspect.hpp"

#include "fastmcpp/app.hpp"
#include "fastmcpp/mcp/handler.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/version.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <stdexcept>

namespace fastmcpp::util::inspect
{
namespace
{

Json opt(const std::optional<std::string>& value)
{
    return value ? Json(*value) : Json(nullptr);
}

Json opt(const std::optional<Json>& value)
{
    return value ? *value : Json(nullptr);
}

Json opt(const std::optional<std::vector<std::string>>& value)
{
    return value ? Json(*value) : Json(nullptr);
}

std::optional<Json> icons_json(const std::optional<std::vector<Icon>>& icons)
{
    if (!icons || icons->empty())
        return std::nullopt;
    return Json(*icons);
}

std::optional<std::vector<std::string>> tags_of(std::vector<std::string> tags)
{
    if (tags.empty())
        return std::nullopt;
    std::sort(tags.begin(), tags.end());
    tags.erase(std::unique(tags.begin(), tags.end()), tags.end());
    return tags;
}

std::string snake_case(const std::string& name)
{
    std::string out;
    for (char c : name)
        if (c >= 'A' && c <= 'Z')
        {
            out.push_back('_');
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        }
        else
            out.push_back(c);
    return out;
}

/// Annotations dumped the way the model_dump() of the SDK models reads: every
/// declared field present (null when unset), snake_case names.
Json dump_annotations(const Json& annotations, const std::vector<std::string>& fields)
{
    Json out = Json::object();
    for (const auto& field : fields)
        out[snake_case(field)] = annotations.contains(field) ? annotations[field] : Json(nullptr);
    for (auto it = annotations.begin(); it != annotations.end(); ++it)
        if (std::find(fields.begin(), fields.end(), it.key()) == fields.end())
            out[snake_case(it.key())] = it.value();
    return out;
}

const std::vector<std::string> kToolAnnotationFields = {"title", "readOnlyHint", "destructiveHint",
                                                        "idempotentHint", "openWorldHint"};
const std::vector<std::string> kResourceAnnotationFields = {"audience", "priority", "lastModified"};

std::string component_key(const char* prefix, const std::string& id,
                          const std::optional<std::string>& version)
{
    return std::string(prefix) + ":" + id + "@" + version.value_or("");
}

std::optional<Json> user_meta(const std::optional<Json>& meta)
{
    if (!meta || meta->is_null())
        return std::nullopt;
    return meta;
}

Json call(const std::function<Json(const Json&)>& handler, int id, const std::string& method,
          Json params = Json::object())
{
    Json response = handler(
        Json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}});
    if (response.contains("error"))
        throw std::runtime_error("inspect: " + method + " failed: " + response["error"].dump());
    return response.value("result", Json::object());
}

Json list_all(const std::function<Json(const Json&)>& handler, int& id, const std::string& method,
              const std::string& field)
{
    Json items = Json::array();
    Json params = Json::object();
    for (;;)
    {
        Json result = call(handler, ++id, method, params);
        if (result.contains(field) && result[field].is_array())
            for (auto& item : result[field])
                items.push_back(item);
        if (!result.contains("nextCursor") || !result["nextCursor"].is_string())
            break;
        params["cursor"] = result["nextCursor"];
    }
    return items;
}

} // namespace

InspectFormat parse_inspect_format(const std::string& format)
{
    if (format == "fastmcp")
        return InspectFormat::FastMCP;
    if (format == "mcp")
        return InspectFormat::Mcp;
    throw std::invalid_argument("Unknown format: " + format);
}

FastMCPInfo inspect_fastmcp(const FastMCP& app)
{
    FastMCPInfo info;
    info.name = app.name();
    info.instructions = app.instructions();
    if (!app.version().empty())
        info.version = app.version();
    info.website_url = app.website_url();
    info.icons = icons_json(app.icons());
    info.fastmcp_version = VERSION_STRING;
    info.mcp_version = protocol::kLatestSupported;
    info.server_generation = 2;

    std::map<std::string, const tools::Tool*> tools_by_name;
    for (const auto& [name, tool] : app.list_all_tools())
        tools_by_name.emplace(name, tool);
    for (const auto& listed : app.list_all_tools_info())
    {
        ToolInfo tool;
        tool.key = component_key("tool", listed.name, listed.version);
        tool.name = listed.name;
        tool.description = listed.description;
        tool.input_schema = listed.inputSchema.is_null() ? Json::object() : listed.inputSchema;
        tool.output_schema = listed.outputSchema;
        if (listed.annotations && listed.annotations->is_object())
            tool.annotations = dump_annotations(*listed.annotations, kToolAnnotationFields);
        tool.title = listed.title;
        tool.icons = icons_json(listed.icons);
        auto found = tools_by_name.find(listed.name);
        if (found != tools_by_name.end() && found->second)
        {
            tool.tags = tags_of(found->second->tags());
            tool.meta = user_meta(found->second->meta());
        }
        info.tools.push_back(std::move(tool));
    }

    for (const auto& [name, prompt] : app.list_all_prompts())
    {
        if (!prompt)
            continue;
        PromptInfo item;
        item.key = component_key("prompt", name, prompt->version);
        item.name = name;
        item.description = prompt->description;
        if (!prompt->arguments.empty())
        {
            Json args = Json::array();
            for (const auto& arg : prompt->arguments)
                args.push_back({{"name", arg.name},
                                {"title", nullptr},
                                {"description", opt(arg.description)},
                                {"required", arg.required}});
            item.arguments = args;
        }
        item.tags = tags_of(prompt->tags);
        item.meta = user_meta(prompt->meta);
        info.prompts.push_back(std::move(item));
    }

    for (const auto& resource : app.list_all_resources())
    {
        ResourceInfo item;
        item.key = component_key("resource", resource.uri, resource.version);
        item.uri = resource.uri;
        item.name = resource.name;
        item.description = resource.description;
        item.mime_type = resource.mime_type.value_or("text/plain");
        if (resource.annotations && resource.annotations->is_object())
            item.annotations = dump_annotations(*resource.annotations, kResourceAnnotationFields);
        item.tags = tags_of(resource.tags);
        item.title = resource.title;
        item.icons = icons_json(resource.icons);
        info.resources.push_back(std::move(item));
    }

    for (const auto& templ : app.list_all_templates())
    {
        TemplateInfo item;
        item.key = component_key("template", templ.uri_template, templ.version);
        item.uri_template = templ.uri_template;
        item.name = templ.name;
        item.description = templ.description;
        item.mime_type = templ.mime_type.value_or("text/plain");
        if (!templ.parameters.is_null())
            item.parameters = templ.parameters;
        if (templ.annotations && templ.annotations->is_object())
            item.annotations = dump_annotations(*templ.annotations, kResourceAnnotationFields);
        item.tags = tags_of(templ.tags);
        item.title = templ.title;
        item.icons = icons_json(templ.icons);
        info.templates.push_back(std::move(item));
    }

    info.capabilities = {{"tools", {{"listChanged", true}}},
                         {"resources", {{"subscribe", false}, {"listChanged", false}}},
                         {"prompts", {{"listChanged", false}}},
                         {"logging", Json::object()}};
    return info;
}

Json fastmcp_info_to_json(const FastMCPInfo& info)
{
    Json tools = Json::array();
    for (const auto& t : info.tools)
        tools.push_back({{"key", t.key},
                         {"name", t.name},
                         {"description", opt(t.description)},
                         {"input_schema", t.input_schema},
                         {"output_schema", opt(t.output_schema)},
                         {"annotations", opt(t.annotations)},
                         {"tags", opt(t.tags)},
                         {"title", opt(t.title)},
                         {"icons", opt(t.icons)},
                         {"meta", opt(t.meta)}});
    Json prompts = Json::array();
    for (const auto& p : info.prompts)
        prompts.push_back({{"key", p.key},
                           {"name", p.name},
                           {"description", opt(p.description)},
                           {"arguments", opt(p.arguments)},
                           {"tags", opt(p.tags)},
                           {"title", opt(p.title)},
                           {"icons", opt(p.icons)},
                           {"meta", opt(p.meta)}});
    Json resources = Json::array();
    for (const auto& r : info.resources)
        resources.push_back({{"key", r.key},
                             {"uri", r.uri},
                             {"name", opt(r.name)},
                             {"description", opt(r.description)},
                             {"mime_type", opt(r.mime_type)},
                             {"annotations", opt(r.annotations)},
                             {"tags", opt(r.tags)},
                             {"title", opt(r.title)},
                             {"icons", opt(r.icons)},
                             {"meta", opt(r.meta)}});
    Json templates = Json::array();
    for (const auto& t : info.templates)
        templates.push_back({{"key", t.key},
                             {"uri_template", t.uri_template},
                             {"name", opt(t.name)},
                             {"description", opt(t.description)},
                             {"mime_type", opt(t.mime_type)},
                             {"parameters", opt(t.parameters)},
                             {"annotations", opt(t.annotations)},
                             {"tags", opt(t.tags)},
                             {"title", opt(t.title)},
                             {"icons", opt(t.icons)},
                             {"meta", opt(t.meta)}});
    return Json{{"server",
                 {{"name", info.name},
                  {"instructions", opt(info.instructions)},
                  {"version", opt(info.version)},
                  {"website_url", opt(info.website_url)},
                  {"icons", opt(info.icons)},
                  {"generation", info.server_generation},
                  {"capabilities", info.capabilities}}},
                {"environment", {{"fastmcp", info.fastmcp_version}, {"mcp", info.mcp_version}}},
                {"tools", tools},
                {"prompts", prompts},
                {"resources", resources},
                {"templates", templates}};
}

std::string format_fastmcp_info(const FastMCPInfo& info)
{
    return fastmcp_info_to_json(info).dump(2);
}

Json mcp_info_to_json(const FastMCP& app)
{
    auto handler = mcp::make_mcp_handler(app);
    int id = 0;
    Json init = call(handler, ++id, "initialize",
                     {{"protocolVersion", protocol::kLatestHandshake},
                      {"capabilities", Json::object()},
                      {"clientInfo", {{"name", "fastmcpp-inspect"}, {"version", VERSION_STRING}}}});
    handler(Json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    Json tools = list_all(handler, id, "tools/list", "tools");
    Json prompts = list_all(handler, id, "prompts/list", "prompts");
    Json resources = list_all(handler, id, "resources/list", "resources");
    Json templates = list_all(handler, id, "resources/templates/list", "resourceTemplates");
    return Json{
        {"environment", {{"fastmcp", VERSION_STRING}, {"mcp", protocol::kLatestSupported}}},
        {"serverInfo", init.value("serverInfo", Json::object())},
        {"instructions", init.contains("instructions") ? init["instructions"] : Json(nullptr)},
        {"capabilities", Json::object()},
        {"tools", tools},
        {"prompts", prompts},
        {"resources", resources},
        {"resourceTemplates", templates}};
}

std::string format_mcp_info(const FastMCP& app)
{
    return mcp_info_to_json(app).dump(2);
}

std::string format_info(const FastMCP& app, InspectFormat format,
                        const std::optional<FastMCPInfo>& info)
{
    if (format == InspectFormat::Mcp)
        return format_mcp_info(app);
    return format_fastmcp_info(info ? *info : inspect_fastmcp(app));
}

} // namespace fastmcpp::util::inspect
