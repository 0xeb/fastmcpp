#include "fastmcpp/providers/proxy_provider.hpp"

#include "fastmcpp/app.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/server/auth_context.hpp"
#include "fastmcpp/server/authorization.hpp"
#include "fastmcpp/server/request_scope.hpp"
#include "fastmcpp/util/pagination.hpp"

#include <algorithm>
#include <iostream>
#include <regex>
#include <set>
#include <sstream>

namespace fastmcpp::providers
{

namespace
{

constexpr int kMethodNotFound = -32601;
constexpr int kInvalidParams = -32602;
constexpr int kSkillsMaxPages = 250;

/// The JSON-RPC error code a failed client call carries, if any.
std::optional<int> rpc_code(const std::exception& e)
{
    if (auto* rpc = dynamic_cast<const RpcError*>(&e))
        return rpc->code();
    if (auto* mcp = dynamic_cast<const McpError*>(&e))
        return mcp->code();
    static const std::regex pattern(R"(JSON-RPC error \((-?\d+)\))");
    std::smatch m;
    const std::string what = e.what();
    if (std::regex_search(what, m, pattern))
        return std::stoi(m[1].str());
    return std::nullopt;
}

bool method_not_found(const std::exception& e)
{
    if (rpc_code(e) == kMethodNotFound)
        return true;
    const std::string what = e.what();
    return what.find("Method not found") != std::string::npos;
}

std::string encode_blob(const std::string& blob)
{
    return util::pagination::base64_decode(blob);
}

resources::ResourceContent to_content(const std::string& uri, client::ReadResourceResult result,
                                      const std::optional<std::string>& fallback_mime)
{
    resources::ResourceContent out;
    out.uri = uri;
    out.mime_type = fallback_mime;
    if (result.contents.empty())
    {
        out.data = std::string();
        return out;
    }
    auto& first = result.contents.front();
    if (auto* text = std::get_if<client::TextResourceContent>(&first))
    {
        if (text->mimeType)
            out.mime_type = text->mimeType;
        out.data = std::move(text->text);
    }
    else
    {
        auto& blob = std::get<client::BlobResourceContent>(first);
        if (blob.mimeType)
            out.mime_type = blob.mimeType;
        const std::string bytes = encode_blob(blob.blob);
        out.data = std::vector<std::uint8_t>(bytes.begin(), bytes.end());
    }
    return out;
}

Json call_result_json(const client::CallToolResult& result)
{
    Json content = Json::array();
    for (const auto& block : result.content)
    {
        if (auto* text = std::get_if<client::TextContent>(&block))
            content.push_back(Json{{"type", "text"}, {"text", text->text}});
        else if (auto* image = std::get_if<client::ImageContent>(&block))
            content.push_back(
                Json{{"type", "image"}, {"data", image->data}, {"mimeType", image->mimeType}});
        else if (auto* audio = std::get_if<client::AudioContent>(&block))
            content.push_back(
                Json{{"type", "audio"}, {"data", audio->data}, {"mimeType", audio->mimeType}});
        else if (auto* link = std::get_if<client::ResourceLinkContent>(&block))
            content.push_back(link->link);
        else if (auto* res = std::get_if<client::EmbeddedResourceContent>(&block))
        {
            Json resource = {{"uri", res->uri}};
            if (res->blob)
                resource["blob"] = *res->blob;
            else
                resource["text"] = res->text;
            if (res->mimeType)
                resource["mimeType"] = *res->mimeType;
            content.push_back(Json{{"type", "resource"}, {"resource", resource}});
        }
    }
    Json out = {{"content", content}, {"isError", result.isError}};
    if (result.structuredContent)
        out["structuredContent"] = *result.structuredContent;
    if (result.meta)
        out["_meta"] = *result.meta;
    return out;
}

std::vector<prompts::PromptMessage> to_messages(const client::GetPromptResult& result)
{
    std::vector<prompts::PromptMessage> out;
    for (const auto& message : result.messages)
    {
        std::string text;
        std::optional<Json> link;
        for (const auto& block : message.content)
            if (auto* t = std::get_if<client::TextContent>(&block))
                text += t->text;
            else if (auto* resource = std::get_if<client::ResourceLinkContent>(&block))
                link = resource->link;
        out.push_back(
            prompts::PromptMessage{message.role == client::Role::Assistant ? "assistant" : "user",
                                   std::move(text), std::move(link)});
    }
    return out;
}

std::vector<std::string> tags_of(const std::optional<Json>& meta)
{
    std::vector<std::string> tags;
    if (meta && meta->is_object() && meta->contains("fastmcp") && (*meta)["fastmcp"].is_object() &&
        (*meta)["fastmcp"].contains("tags") && (*meta)["fastmcp"]["tags"].is_array())
        for (const auto& t : (*meta)["fastmcp"]["tags"])
            if (t.is_string())
                tags.push_back(t.get<std::string>());
    return tags;
}

std::optional<Json> forward_meta(const std::optional<std::string>& version)
{
    Json meta = Json::object();
    if (auto scope = server::current_request_scope();
        scope && scope->meta && scope->meta->is_object())
        meta = *scope->meta;
    for (const auto* key :
         {"io.modelcontextprotocol/protocolVersion", "io.modelcontextprotocol/clientInfo",
          "io.modelcontextprotocol/clientCapabilities", "session_id", "client_extensions",
          "fastmcpp/protocolEra", "fastmcpp/mcpNameHeader", "fastmcpp/httpHeaders",
          "fastmcpp/negotiatedVersion"})
        meta.erase(key);
    if (version)
    {
        auto& data = meta["fastmcp"];
        if (!data.is_object())
            data = Json::object();
        if (!data.contains("version"))
            data["version"] = *version;
    }
    if (meta.empty())
        return std::nullopt;
    return meta;
}

bool has_dot_segment(const std::string& uri)
{
    std::istringstream path(uri.substr(0, uri.find_first_of("?#")));
    std::string segment;
    while (std::getline(path, segment, '/'))
    {
        const auto decoded = resources::url_decode(segment);
        if (decoded == "." || decoded == "..")
            return true;
    }
    return false;
}

/// Raw request through @p client, raising a JSON-RPC error as RpcError.
Json send(client::Client& client, const std::string& method, const Json& params)
{
    Json response = client.call(method, params);
    if (response.is_object() && response.contains("error") && response["error"].is_object())
    {
        const Json& error = response["error"];
        throw RpcError("JSON-RPC error: " + error.value("message", std::string("Unknown error")),
                       error.value("code", 0), error.contains("data") ? error["data"] : Json());
    }
    if (response.is_object() && response.contains("result") && response.contains("jsonrpc"))
        return response["result"];
    return response;
}

} // namespace

ProxyProvider::ProxyProvider(ClientFactory client_factory)
    : ProxyProvider(std::move(client_factory), Options{})
{
}

ProxyProvider::ProxyProvider(ClientFactory client_factory, Options options)
    : client_factory_(std::move(client_factory)), options_(options)
{
    if (!client_factory_)
        throw ValidationError("ProxyProvider requires a client factory");
}

client::Client ProxyProvider::connect() const
{
    auto client = client_factory_();
    if (!client.server_info())
    {
        if (options_.skills)
            client.set_extension(skills::kSkillsExtensionId);
        client.connect();
    }
    return client;
}

std::vector<std::shared_ptr<server::ServerExtension>> ProxyProvider::required_extensions() const
{
    if (!options_.skills)
        return {};
    return {std::make_shared<skills::SkillsExtension>()};
}

bool ProxyProvider::fresh(std::chrono::steady_clock::time_point at) const
{
    return options_.cache_ttl.count() > 0 &&
           std::chrono::steady_clock::now() - at < options_.cache_ttl;
}

// ---------------------------------------------------------------------------
// Components
// ---------------------------------------------------------------------------

tools::Tool ProxyProvider::make_tool(const client::ToolInfo& info) const
{
    const std::string name = info.name;
    tools::Tool::Fn fn = [this, name, version = info.version](const Json& args) -> Json
    {
        auto client = connect();
        client::CallToolOptions options;
        options.meta = forward_meta(version);
        auto result = client.call_tool_mcp(name, args.is_object() ? args : Json::object(), options);
        Json out = call_result_json(result);
        if (result.isError)
        {
            std::string text = "tool error";
            for (const auto& block : result.content)
                if (auto* t = std::get_if<client::TextContent>(&block))
                {
                    text = t->text;
                    break;
                }
            throw Error(text);
        }
        return out;
    };
    tools::Tool tool(info.name, info.inputSchema, info.outputSchema.value_or(Json()),
                     std::move(fn));
    if (info.title)
        tool.set_title(*info.title);
    if (info.description)
        tool.set_description(*info.description);
    if (info.icons)
        tool.set_icons(*info.icons);
    if (info.version)
        tool.set_version(*info.version);
    if (info.annotations)
        tool.set_annotations(*info.annotations);
    if (info.app)
        tool.set_app(*info.app);
    if (info._meta && info._meta->is_object())
        tool.set_meta(*info._meta);
    tool.set_tags(tags_of(info._meta));
    return tool;
}

resources::Resource ProxyProvider::make_resource(const client::ResourceInfo& info) const
{
    resources::Resource res;
    res.uri = info.uri;
    res.name = info.name;
    res.version = info.version;
    res.description = info.description;
    res.mime_type = info.mimeType;
    res.title = info.title;
    res.annotations = info.annotations;
    res.icons = info.icons;
    res.app = info.app;
    res.tags = tags_of(info._meta);
    const std::string uri = info.uri;
    const auto mime = info.mimeType;
    res.provider = [this, uri, mime, version = info.version](const Json&)
    {
        auto client = connect();
        return to_content(
            uri, client.read_resource_mcp(uri, client::CacheMode::Use, forward_meta(version)),
            mime);
    };
    return res;
}

resources::ResourceTemplate ProxyProvider::make_template(const client::ResourceTemplate& info) const
{
    resources::ResourceTemplate templ;
    templ.uri_template = info.uriTemplate;
    templ.name = info.name;
    templ.version = info.version;
    templ.description = info.description;
    templ.mime_type = info.mimeType;
    templ.title = info.title;
    templ.annotations = info.annotations;
    templ.icons = info.icons;
    templ.app = info.app;
    templ.parameters = info.parameters.value_or(Json::object());
    templ.tags = tags_of(info._meta);
    templ.proxy = true;
    templ.parse();
    const auto mime = info.mimeType;
    templ.provider = [this, mime, version = info.version](const Json& params)
    {
        const std::string uri = params.at("uri").get<std::string>();
        if (has_dot_segment(uri))
            throw ResourceSecurityError("Unknown resource: '" + uri + "'");
        auto client = connect();
        return to_content(
            uri, client.read_resource_mcp(uri, client::CacheMode::Use, forward_meta(version)),
            mime);
    };
    return templ;
}

prompts::Prompt ProxyProvider::make_prompt(const client::PromptInfo& info) const
{
    prompts::Prompt prompt;
    prompt.name = info.name;
    prompt.version = info.version;
    prompt.description = info.description;
    if (info.arguments)
        for (const auto& arg : *info.arguments)
            prompt.arguments.push_back(
                prompts::PromptArgument{arg.name, arg.description, arg.required});
    prompt.tags = tags_of(info._meta);
    const std::string name = info.name;
    prompt.generator = [this, name, version = info.version](const Json& args)
    {
        auto client = connect();
        return to_messages(client.get_prompt_mcp(name, args.is_object() ? args : Json::object(),
                                                 forward_meta(version)));
    };
    return prompt;
}

std::vector<tools::Tool> ProxyProvider::list_tools() const
{
    return list_tools_for_pin({});
}

std::vector<tools::Tool> ProxyProvider::list_tools_for_pin(const util::versions::Pin& pin) const
{
    std::vector<tools::Tool> out;
    try
    {
        auto client = connect();
        for (const auto& info : client.list_tools())
        {
            auto variant = util::versions::resolve_advertised(info, pin);
            if (variant.version != info.version)
            {
                variant.outputSchema.reset();
                variant.inputSchema = Json{{"type", "object"}};
            }
            out.push_back(make_tool(variant));
        }
    }
    catch (const std::exception& e)
    {
        if (!method_not_found(e))
        {
            if (options_.error_strategy == ProxyErrorStrategy::Raise)
                throw;
            std::cerr << "[fastmcpp] Error listing tools from proxy backend: " << e.what() << "\n";
            return {};
        }
    }
    if (pin)
        return out;
    std::lock_guard<std::mutex> lock(mutex_);
    tools_ = {out, std::chrono::steady_clock::now(), true};
    return out;
}

std::vector<tools::Tool> ProxyProvider::cached_tools() const
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tools_.valid && fresh(tools_.at))
            return tools_.items;
    }
    return list_tools();
}

std::optional<tools::Tool> ProxyProvider::get_tool(const std::string& name) const
{
    std::optional<tools::Tool> best;
    for (auto& tool : cached_tools())
        if (tool.name() == name &&
            (!best || util::versions::newer(tool.version(), best->version())))
            best = std::move(tool);
    return best;
}

std::vector<resources::Resource> ProxyProvider::list_resources() const
{
    return list_resources_for_pin(std::nullopt);
}

std::vector<resources::Resource>
ProxyProvider::list_resources_for_pin(const util::versions::Pin& pin) const
{
    std::vector<resources::Resource> out;
    try
    {
        auto client = connect();
        for (const auto& info : client.list_resources())
        {
            auto component = make_resource(util::versions::resolve_advertised(info, pin));
            component.available_versions = util::versions::advertised_versions(info._meta);
            out.push_back(std::move(component));
        }
    }
    catch (const std::exception& e)
    {
        if (!method_not_found(e))
        {
            if (options_.error_strategy == ProxyErrorStrategy::Raise)
                throw;
            std::cerr << "[fastmcpp] Error listing resources from proxy backend: " << e.what()
                      << "\n";
            return {};
        }
    }
    if (pin)
        return out;
    std::lock_guard<std::mutex> lock(mutex_);
    resources_ = {out, std::chrono::steady_clock::now(), true};
    return out;
}

std::vector<resources::Resource> ProxyProvider::cached_resources() const
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (resources_.valid && fresh(resources_.at))
            return resources_.items;
    }
    return list_resources();
}

std::optional<resources::Resource> ProxyProvider::get_resource(const std::string& uri) const
{
    for (auto& res : cached_resources())
        if (res.uri == uri)
            return res;
    return std::nullopt;
}

std::vector<resources::ResourceTemplate> ProxyProvider::list_resource_templates() const
{
    return list_resource_templates_for_pin(std::nullopt);
}

std::vector<resources::ResourceTemplate>
ProxyProvider::list_resource_templates_for_pin(const util::versions::Pin& pin) const
{
    std::vector<resources::ResourceTemplate> out;
    try
    {
        auto client = connect();
        for (const auto& info : client.list_resource_templates())
        {
            auto component = make_template(util::versions::resolve_advertised(info, pin));
            component.available_versions = util::versions::advertised_versions(info._meta);
            out.push_back(std::move(component));
        }
    }
    catch (const std::exception& e)
    {
        if (!method_not_found(e))
        {
            if (options_.error_strategy == ProxyErrorStrategy::Raise)
                throw;
            std::cerr << "[fastmcpp] Error listing resource templates from proxy backend: "
                      << e.what() << "\n";
            return {};
        }
    }
    if (pin)
        return out;
    std::lock_guard<std::mutex> lock(mutex_);
    templates_ = {out, std::chrono::steady_clock::now(), true};
    return out;
}

std::vector<resources::ResourceTemplate> ProxyProvider::cached_templates() const
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (templates_.valid && fresh(templates_.at))
            return templates_.items;
    }
    return list_resource_templates();
}

std::optional<resources::ResourceTemplate>
ProxyProvider::get_resource_template(const std::string& uri) const
{
    for (auto& templ : cached_templates())
        if (templ.forward_uri(uri))
        {
            templ.bind_proxy_uri(uri);
            return templ;
        }
    return std::nullopt;
}

std::vector<prompts::Prompt> ProxyProvider::list_prompts() const
{
    return list_prompts_for_pin(std::nullopt);
}

std::vector<prompts::Prompt>
ProxyProvider::list_prompts_for_pin(const util::versions::Pin& pin) const
{
    std::vector<prompts::Prompt> out;
    try
    {
        auto client = connect();
        for (const auto& info : client.list_prompts())
        {
            auto component = make_prompt(util::versions::resolve_advertised(info, pin));
            component.available_versions = util::versions::advertised_versions(info._meta);
            out.push_back(std::move(component));
        }
    }
    catch (const std::exception& e)
    {
        if (!method_not_found(e))
        {
            if (options_.error_strategy == ProxyErrorStrategy::Raise)
                throw;
            std::cerr << "[fastmcpp] Error listing prompts from proxy backend: " << e.what()
                      << "\n";
            return {};
        }
    }
    if (pin)
        return out;
    std::lock_guard<std::mutex> lock(mutex_);
    prompts_ = {out, std::chrono::steady_clock::now(), true};
    return out;
}

std::vector<prompts::Prompt> ProxyProvider::cached_prompts() const
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (prompts_.valid && fresh(prompts_.at))
            return prompts_.items;
    }
    return list_prompts();
}

std::optional<prompts::Prompt> ProxyProvider::get_prompt(const std::string& name) const
{
    for (auto& prompt : cached_prompts())
        if (prompt.name == name)
            return prompt;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Skills
// ---------------------------------------------------------------------------

std::vector<skills::MCPSkill> ProxyProvider::backend_skills() const
{
    auto client = connect();
    if (!client.is_modern())
        return {};
    std::vector<skills::MCPSkill> entries;
    std::optional<std::string> cursor;
    std::set<std::string> seen;
    for (int page = 0; page < kSkillsMaxPages; ++page)
    {
        Json params = Json::object();
        if (cursor)
            params["cursor"] = *cursor;
        Json body;
        try
        {
            body = send(client, "skills/list", params);
        }
        catch (const std::exception& e)
        {
            if (method_not_found(e))
                return {};
            throw;
        }
        if (!body.contains("skills") || !body["skills"].is_array() ||
            (body.contains("nextCursor") && !body["nextCursor"].is_null() &&
             !body["nextCursor"].is_string()))
            throw RpcError("Backend returned an invalid skills/list result", -32603);
        for (const auto& entry : body["skills"])
        {
            try
            {
                entries.push_back(skills::MCPSkill::from_json(entry));
            }
            catch (const std::exception&)
            {
                std::cerr
                    << "[fastmcpp] Omitting an invalid Skills entry from backend skills/list\n";
            }
        }
        if (!body.contains("nextCursor") || body["nextCursor"].is_null())
            return entries;
        const std::string next = body["nextCursor"].get<std::string>();
        if (!seen.insert(next).second)
            return entries;
        cursor = next;
    }
    throw std::runtime_error("Reached auto-pagination limit (" + std::to_string(kSkillsMaxPages) +
                             " pages) listing the backend's skills");
}

std::optional<skills::MCPSkill> ProxyProvider::backend_skill(const std::string& uri) const
{
    auto client = connect();
    if (!client.is_modern())
        return std::nullopt;
    try
    {
        Json body = send(client, "skills/get", Json{{"uri", uri}});
        try
        {
            return skills::MCPSkill::from_json(body.at("skill"));
        }
        catch (const std::exception&)
        {
            std::cerr << "[fastmcpp] Omitting an invalid Skills entry from backend skills/get\n";
            return std::nullopt;
        }
    }
    catch (const std::exception& e)
    {
        const auto code = rpc_code(e);
        if (code == kInvalidParams || code == kMethodNotFound || method_not_found(e))
            return std::nullopt;
        throw;
    }
}

bool ProxyProvider::serves_resource(const FastMCP& server, const std::string& uri) const
{
    // A read of `uri` on `server` resolves local resources and templates
    // first, then providers in order: concrete resources before templates.
    if (server.resources().has(uri) || server.resources().match_template(uri))
        return false;
    for (const auto& provider : server.providers())
    {
        if (auto res = provider->get_resource_transformed(uri))
        {
            if (provider.get() != this ||
                !server.component_enabled(transforms::ComponentRef::of(*res)))
                return false;
            return res->auth.empty() ||
                   server::component_auth_allows(
                       res->auth, server::AuthComponent{
                                      "resource", uri,
                                      std::set<std::string>(res->tags.begin(), res->tags.end())});
        }
        if (provider->has_resource_ignoring_visibility(uri))
            return false;
    }
    for (const auto& provider : server.providers())
        if (auto templ = provider->get_resource_template_transformed(uri))
            return provider.get() == this &&
                   server.component_enabled(transforms::ComponentRef::of(*templ)) &&
                   server::component_auth_allows(
                       templ->auth,
                       server::AuthComponent{
                           "resource_template", templ->uri_template,
                           std::set<std::string>(templ->tags.begin(), templ->tags.end())});
    return false;
}

bool ProxyProvider::is_served(const FastMCP& server, const skills::MCPSkill& entry) const
{
    if (!entry.resources)
        return false;
    for (const auto& record : *entry.resources)
    {
        if (!serves_resource(server, record.uri))
            return false;
        if (!server.may_read_resource(record.uri))
            return false;
    }
    return true;
}

std::vector<skills::MCPSkill> ProxyProvider::list_skill_entries(const FastMCP& server) const
{
    std::vector<skills::MCPSkill> out;
    for (auto& entry : backend_skills())
        if (is_served(server, entry))
            out.push_back(std::move(entry));
    return out;
}

std::optional<skills::MCPSkill> ProxyProvider::get_skill_entry(const FastMCP& server,
                                                               const std::string& uri) const
{
    auto entry = backend_skill(uri);
    if (!entry || !is_served(server, *entry))
        return std::nullopt;
    return entry;
}

bool ProxyProvider::offers_skills() const
{
    return options_.skills && !has_transforms();
}

std::vector<std::string> ProxyProvider::skill_uris(const std::optional<std::string>& uri) const
{
    if (!uri)
    {
        std::vector<std::string> out;
        for (const auto& entry : backend_skills())
            out.push_back(entry.uri);
        return out;
    }
    auto entry = backend_skill(*uri);
    if (!entry)
        return {};
    return {entry->uri};
}

} // namespace fastmcpp::providers
