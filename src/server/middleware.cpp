#include "fastmcpp/server/middleware.hpp"

#include "fastmcpp/app.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/prompts/manager.hpp"
#include "fastmcpp/resources/manager.hpp"
#include "fastmcpp/server/context.hpp"
#include "fastmcpp/server/middleware_pipeline.hpp"
#include "fastmcpp/server/server.hpp"

namespace fastmcpp::server
{

std::optional<std::string> CachingMiddleware::visible_components(const MiddlewareContext& ctx)
{
    if (!ctx.server)
        return std::string{};
    const auto& app = *ctx.server;
    Json keys = Json::array({current_principal().value_or("")});
    auto add = [&](const std::string& name, const std::optional<std::string>& version)
    { keys.push_back({name, version.value_or("")}); };
    if (ctx.method == "tools/call")
    {
        auto tool = app.find_tool_info(ctx.tool_name.value_or(""));
        if (!tool)
            return std::nullopt;
        add(tool->name, tool->version);
    }
    else if (ctx.method == "tools/list")
    {
        for (const auto& tool : app.list_all_tools_info())
        {
            add(tool.name, tool.version);
            if (tool._meta && tool._meta->contains("fastmcp") &&
                tool._meta->at("fastmcp").contains("versions"))
                keys.push_back(tool._meta->at("fastmcp").at("versions"));
        }
    }
    else if (ctx.method == "prompts/list" || ctx.method == "prompts/get")
    {
        const auto pin = util::versions::component_pin(ctx.message.value("params", Json::object()));
        for (const auto& prompt : app.list_prompt_components(pin))
            if (ctx.method == "prompts/list" || prompt.name == ctx.prompt_name)
            {
                add(prompt.name, prompt.version);
                keys.push_back(prompt.available_versions);
            }
    }
    else if (ctx.method == "resources/list" || ctx.method == "resources/read")
    {
        const auto pin = util::versions::component_pin(ctx.message.value("params", Json::object()));
        for (const auto& resource : app.list_all_resources(pin))
            if (ctx.method == "resources/list" || resource.uri == ctx.resource_uri)
            {
                add(resource.uri, resource.version);
                keys.push_back(resource.available_versions);
            }
        if (ctx.method == "resources/read" && ctx.resource_uri && keys.size() == 1)
            for (auto& resource : app.list_all_templates(pin))
            {
                resource.parse();
                if (resource.match(*ctx.resource_uri))
                {
                    add(resource.uri_template, resource.version);
                    keys.push_back(resource.available_versions);
                }
            }
    }
    if (keys.size() == 1 && (ctx.method == "prompts/get" || ctx.method == "resources/read"))
        return std::nullopt;
    return keys.dump();
}

void ToolInjectionMiddleware::add_prompt_tools(const prompts::PromptManager& pm)
{
    // list_prompts tool
    add_tool("list_prompts", "List all available prompts from the server",
             Json{{"type", "object"}, {"properties", Json::object()}, {"required", Json::array()}},
             [&pm](const Json& /*args*/) -> Json
             {
                 Context ctx(resources::ResourceManager(), pm);
                 auto prompts_list = ctx.list_prompts();

                 Json prompt_list = Json::array();
                 for (const auto& prompt : prompts_list)
                 {
                     Json prompt_obj = {{"name", prompt.name}};
                     if (prompt.description)
                         prompt_obj["description"] = *prompt.description;
                     else
                         prompt_obj["description"] = nullptr;

                     // Build arguments list
                     Json args_list = Json::array();
                     for (const auto& arg : prompt.arguments)
                     {
                         Json arg_obj = {{"name", arg.name}, {"required", arg.required}};
                         if (arg.description)
                             arg_obj["description"] = *arg.description;
                         args_list.push_back(arg_obj);
                     }
                     prompt_obj["arguments"] = args_list;

                     prompt_list.push_back(prompt_obj);
                 }

                 return Json{{"prompts", prompt_list}};
             });

    // get_prompt tool
    add_tool(
        "get_prompt", "Get and render a specific prompt with arguments",
        Json{{"type", "object"},
             {"properties",
              Json{{"name",
                    Json{{"type", "string"}, {"description", "The name of the prompt to render"}}},
                   {"arguments", Json{{"type", "object"},
                                      {"description", "Arguments to pass to the prompt template"},
                                      {"additionalProperties", true}}}}},
             {"required", Json::array({"name"})}},
        [&pm](const Json& args) -> Json
        {
            std::string name = args.at("name").get<std::string>();
            Json arguments = args.value("arguments", Json::object());

            Context ctx(resources::ResourceManager(), pm);
            std::string rendered = ctx.get_prompt(name, arguments);

            Json messages = Json::array(
                {Json{{"role", "user"},
                      {"content", Json::array({Json{{"type", "text"}, {"text", rendered}}})}}});

            return Json{{"name", name},
                        {"description", nullptr},
                        {"arguments", Json::array()},
                        {"messages", messages}};
        });
}

void ToolInjectionMiddleware::add_resource_tools(const resources::ResourceManager& rm)
{
    // list_resources tool
    add_tool("list_resources", "List all available resources from the server",
             Json{{"type", "object"}, {"properties", Json::object()}, {"required", Json::array()}},
             [&rm](const Json& /*args*/) -> Json
             {
                 // Preserve full metadata in MCP-like structure
                 Context ctx(rm, prompts::PromptManager());
                 auto resources = ctx.list_resources();

                 Json resource_list = Json::array();
                 for (const auto& res : resources)
                 {
                     resource_list.push_back(
                         Json{{"uri", res.id.value},
                              {"name", res.id.value},
                              {"description", nullptr},
                              {"mimeType", res.metadata.value("mimeType", "text/plain")},
                              {"annotations", res.metadata.value("annotations", Json::object())},
                              {"metadata", res.metadata}});
                 }

                 return Json{{"resources", resource_list}};
             });

    // read_resource tool
    add_tool("read_resource", "Read the contents of a specific resource",
             Json{{"type", "object"},
                  {"properties",
                   Json{{"uri", Json{{"type", "string"},
                                     {"description", "The URI of the resource to read"}}}}},
                  {"required", Json::array({"uri"})}},
             [&rm](const Json& args) -> Json
             {
                 std::string uri = args.at("uri").get<std::string>();

                 Context ctx(rm, prompts::PromptManager());
                 std::string content = ctx.read_resource(uri);

                 Json contents = Json::array(
                     {Json{{"uri", uri}, {"mimeType", "text/plain"}, {"text", content}}});

                 return Json{{"contents", contents}};
             });
}

void ToolInjectionMiddleware::add_tool(const std::string& name, const std::string& description,
                                       const Json& input_schema,
                                       std::function<Json(const Json&)> handler)
{
    InjectedTool tool{name, description, input_schema, std::move(handler)};
    auto existing = tool_index_.find(name);
    if (existing != tool_index_.end())
    {
        tools_[existing->second] = std::move(tool); // one tool per name, the last one wins
        return;
    }
    tool_index_[name] = tools_.size();
    tools_.push_back(std::move(tool));
}

namespace
{
Json run_injected_tool(const std::function<Json(const Json&)>& handler, const Json& args)
{
    try
    {
        return handler(args);
    }
    catch (const std::exception& e)
    {
        // Return MCP error response
        return Json{
            {"content",
             Json::array({Json{{"type", "text"},
                               {"text", std::string("Tool execution error: ") + e.what()}}})},
            {"isError", true}};
    }
}
} // namespace

AfterHook ToolInjectionMiddleware::create_tools_list_hook()
{
    // Capture 'this' to access tools_
    return [this](const std::string& route, const Json& /*payload*/, Json& response)
    {
        if (route != "tools/list")
            return; // Not our concern

        // Injected tools first; a listed tool with the same name is replaced, not repeated.
        Json merged = Json::array();
        for (const auto& tool : tools_)
        {
            if (shadowed_.count(tool.name))
                continue; // an earlier injection middleware owns this name
            merged.push_back(Json{{"name", tool.name},
                                  {"description", tool.description},
                                  {"inputSchema", tool.input_schema}});
        }
        if (response.contains("tools") && response["tools"].is_array())
        {
            for (const auto& listed : response["tools"])
            {
                if (listed.is_object())
                {
                    const auto name = listed.find("name");
                    if (name != listed.end() && name->is_string() &&
                        tool_index_.count(name->get<std::string>()) &&
                        !shadowed_.count(name->get<std::string>()))
                        continue;
                }
                merged.push_back(listed);
            }
        }
        response["tools"] = std::move(merged);
    };
}

void ToolInjectionMiddleware::register_routes(Server& srv) const
{
    for (const auto& tool : tools_)
    {
        const bool registered =
            srv.route_injected(tool.name, [handler = tool.handler](const Json& args)
                               { return run_injected_tool(handler, args); });
        if (registered)
            shadowed_.erase(tool.name);
        else
            shadowed_.insert(tool.name);
    }
}

BeforeHook ToolInjectionMiddleware::create_tools_call_hook()
{
    // Capture 'this' to access tools_ and tool_index_
    return [this](const std::string& route, const Json& payload) -> std::optional<Json>
    {
        // The MCP handler calls server.handle(tool_name, arguments)
        // So 'route' is the tool name, and 'payload' is the tool arguments

        // Check if this is one of our injected tools
        auto it = tool_index_.find(route);
        if (it == tool_index_.end())
            return std::nullopt; // Not our tool, continue to normal handler

        // Execute the injected tool
        return run_injected_tool(tools_[it->second].handler, payload);
    };
}

ToolInjectionMiddleware make_prompt_tool_middleware(const prompts::PromptManager& pm)
{
    ToolInjectionMiddleware mw;
    mw.add_prompt_tools(pm);
    return mw;
}

ToolInjectionMiddleware make_resource_tool_middleware(const resources::ResourceManager& rm)
{
    ToolInjectionMiddleware mw;
    mw.add_resource_tools(rm);
    return mw;
}

} // namespace fastmcpp::server
