#include "fastmcpp/app.hpp"

#include "fastmcpp/apps/config.hpp"
#include "fastmcpp/client/client.hpp"
#include "fastmcpp/client/types.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/mcp/handler.hpp"
#include "fastmcpp/providers/openapi_provider.hpp"
#include "fastmcpp/providers/provider.hpp"
#include "fastmcpp/resources/template.hpp"
#include "fastmcpp/server/events.hpp"
#include "fastmcpp/server/extension.hpp"
#include "fastmcpp/server/middleware_pipeline.hpp"
#include "fastmcpp/server/request_notifications.hpp"
#include "fastmcpp/server/request_scope.hpp"
#ifdef FASTMCPP_HAS_SERVER_AUTH
#include "fastmcpp/server/oauth_proxy.hpp"
#endif
#include "fastmcpp/server/auth.hpp"
#include "fastmcpp/server/sessions.hpp"
#include "fastmcpp/settings.hpp"
#include "fastmcpp/util/http_methods.hpp"
#include "fastmcpp/util/json_schema.hpp"
#include "fastmcpp/util/pagination.hpp"
#include "fastmcpp/util/schema_build.hpp"

#include <algorithm>
#include <chrono>
#include <unordered_set>
#include <utility>

namespace fastmcpp
{

FastMCP& FastMCP::set_auth(std::shared_ptr<server::auth::AuthProvider> provider)
{
#ifdef FASTMCPP_HAS_SERVER_AUTH
    if (auto* proxy = dynamic_cast<server::auth::OAuthProxy*>(provider.get()))
    {
        const auto& icons = server_.icons();
        proxy->set_server_info(
            name(),
            icons && !icons->empty() ? std::optional<std::string>((*icons)[0].src) : std::nullopt,
            server_.website_url());
    }
#endif
    auth_ = std::move(provider);
    return *this;
}

FastMCP::FastMCP(std::string name, std::string version, std::optional<std::string> website_url,
                 std::optional<std::vector<Icon>> icons, std::optional<std::string> instructions,
                 std::vector<std::shared_ptr<providers::Provider>> providers, int list_page_size,
                 bool dereference_schemas, std::optional<std::string> description)
    : server_(std::move(name), std::move(version), std::move(website_url), std::move(icons),
              std::move(instructions)),
      providers_(std::move(providers)), list_page_size_(list_page_size),
      dereference_schemas_(dereference_schemas)
{
    server_.set_description(std::move(description));
    if (list_page_size < 0)
        throw ValidationError("list_page_size must be >= 0");
    for (const auto& provider : providers_)
        if (!provider)
            throw ValidationError("provider cannot be null");
    for (const auto& provider : providers_)
        register_bundled_extensions(provider->required_extensions());
    subscription_node_ = std::make_shared<server::SubscriptionNode>();
    set_subscriptions_listen_enabled(Settings::from_env().enable_subscriptions_listen);
}

FastMCP::FastMCP(std::string name, std::string version, std::optional<std::string> website_url,
                 std::optional<std::vector<Icon>> icons,
                 std::vector<std::shared_ptr<providers::Provider>> providers, int list_page_size,
                 bool dereference_schemas)
    : FastMCP(std::move(name), std::move(version), std::move(website_url), std::move(icons),
              std::nullopt, std::move(providers), list_page_size, dereference_schemas)
{
}

FastMCP::FastMCP(std::string name, std::string version, std::optional<std::string> website_url,
                 std::optional<std::vector<Icon>> icons,
                 std::initializer_list<std::shared_ptr<providers::Provider>> providers,
                 int list_page_size, bool dereference_schemas)
    : FastMCP(std::move(name), std::move(version), std::move(website_url), std::move(icons),
              std::nullopt, std::vector<std::shared_ptr<providers::Provider>>(providers),
              list_page_size, dereference_schemas)
{
}

std::unique_ptr<FastMCP> FastMCP::from_openapi(Json openapi_spec,
                                               std::optional<std::string> base_url,
                                               std::string name, bool validate_output,
                                               std::map<std::string, std::string> mcp_names)
{
    providers::OpenAPIProvider::Options options;
    options.validate_output = validate_output;
    options.mcp_names = std::move(mcp_names);
    auto provider = std::make_shared<providers::OpenAPIProvider>(
        std::move(openapi_spec), std::move(base_url), std::move(options));
    return std::make_unique<FastMCP>(std::move(name), fastmcpp::VERSION_STRING, std::nullopt,
                                     std::nullopt, std::nullopt,
                                     std::vector<std::shared_ptr<providers::Provider>>{provider});
}

namespace
{
using providers::transforms::ComponentKind;
using providers::transforms::ComponentRef;

std::vector<std::string> meta_tags_of(const std::optional<Json>& meta)
{
    std::vector<std::string> tags;
    if (meta && meta->is_object() && meta->contains("fastmcp") && (*meta)["fastmcp"].is_object())
    {
        const auto& fastmcp = (*meta)["fastmcp"];
        if (fastmcp.contains("tags") && fastmcp["tags"].is_array())
            for (const auto& tag : fastmcp["tags"])
                if (tag.is_string())
                    tags.push_back(tag.get<std::string>());
    }
    return tags;
}

ComponentRef tool_ref(const client::ToolInfo& info)
{
    return {ComponentKind::Tool, info.name, {}, info.version, meta_tags_of(info._meta)};
}

/// Set while a lookup lists components as if no visibility rule applied.
thread_local int t_ignore_visibility = 0;

struct IgnoreVisibility
{
    IgnoreVisibility()
    {
        ++t_ignore_visibility;
    }
    ~IgnoreVisibility()
    {
        --t_ignore_visibility;
    }
    IgnoreVisibility(const IgnoreVisibility&) = delete;
    IgnoreVisibility& operator=(const IgnoreVisibility&) = delete;
};

/// A concrete resource exists at the URI but is hidden. Callers see a NotFoundError; mounting
/// parents re-throw it instead of falling through to another source for the same URI.
struct HiddenResourceError : NotFoundError
{
    using NotFoundError::NotFoundError;
};

fastmcpp::Json schema_from_schema_or_simple(const fastmcpp::Json& schema_or_simple)
{
    return fastmcpp::util::schema_build::to_object_schema_from_simple(schema_or_simple);
}

fastmcpp::Json build_resource_template_parameters_schema(const std::string& uri_template)
{
    const auto path_params = fastmcpp::resources::extract_path_params(uri_template);
    const auto query_params = fastmcpp::resources::extract_query_params(uri_template);

    fastmcpp::Json properties = fastmcpp::Json::object();
    fastmcpp::Json required = fastmcpp::Json::array();

    for (const auto& p : path_params)
    {
        properties[p] = fastmcpp::Json{{"type", "string"}};
        required.push_back(p);
    }
    for (const auto& p : query_params)
        properties[p] = fastmcpp::Json{{"type", "string"}};

    return fastmcpp::Json{
        {"type", "object"},
        {"properties", properties},
        {"required", required},
    };
}

bool has_ui_scheme(const std::string& uri)
{
    return uri.rfind("ui://", 0) == 0;
}

std::optional<std::string> normalize_ui_mime(const std::string& uri,
                                             const std::optional<std::string>& mime_type)
{
    if (mime_type)
        return mime_type;
    if (has_ui_scheme(uri))
        return std::string("text/html;profile=mcp-app");
    return mime_type;
}

bool component_allowed(const std::vector<server::AuthCheck>& auth, const char* type,
                       const std::string& key, const std::vector<std::string>& tags)
{
    if (auth.empty())
        return true;
    return server::component_auth_allows(
        auth, server::AuthComponent{type, key, std::set<std::string>(tags.begin(), tags.end())});
}

bool tool_allowed(const tools::Tool& tool, const std::string& name)
{
    return component_allowed(tool.auth(), "tool", name, tool.tags());
}

bool resource_allowed(const resources::Resource& res)
{
    return component_allowed(res.auth, "resource", res.uri, res.tags);
}

bool template_allowed(const resources::ResourceTemplate& templ)
{
    return component_allowed(templ.auth, "resource_template", templ.uri_template, templ.tags);
}

bool prompt_allowed(const prompts::Prompt& prompt, const std::string& name)
{
    return component_allowed(prompt.auth, "prompt", name, prompt.tags);
}

void validate_resource_app_config(const std::optional<fastmcpp::AppConfig>& app)
{
    if (!app)
        return;
    if (app->resource_uri)
        throw fastmcpp::ValidationError(
            "AppConfig.resource_uri is not applicable for resources/resource templates");
    if (app->visibility)
        throw fastmcpp::ValidationError(
            "AppConfig.visibility is not applicable for resources/resource templates");
}
} // namespace

static void disable_registered(FastMCP& app, const ComponentRef& component)
{
    providers::transforms::ComponentFilter filter;
    filter.keys = std::set<std::string>{component.key()};
    app.disable(filter);
}

FastMCP& FastMCP::tool(std::string name, const Json& input_schema_or_simple, tools::Tool::Fn fn,
                       ToolOptions options)
{
    auto input_schema = schema_from_schema_or_simple(input_schema_or_simple);
    // An empty output schema means none: no outputSchema is advertised.
    if (options.output_schema.is_object() && options.output_schema.empty())
        options.output_schema = Json();

    tools::Tool t{std::move(name),
                  std::move(input_schema),
                  std::move(options.output_schema),
                  std::move(fn),
                  std::move(options.title),
                  std::move(options.description),
                  std::move(options.icons),
                  std::move(options.exclude_args),
                  options.task_support,
                  std::move(options.app),
                  std::move(options.version)};
    if (options.timeout)
        t.set_timeout(*options.timeout);
    if (options.sequential)
        t.set_sequential(true);
    t.set_tags(std::move(options.tags));
    t.set_auth(std::move(options.auth));

    tools_.register_tool(t);
    if (!options.enabled)
        disable_registered(*this, ComponentRef::of(t));
    return *this;
}

FastMCP& FastMCP::tool(std::string name, tools::Tool::Fn fn, ToolOptions options)
{
    return tool(std::move(name), Json::object(), std::move(fn), std::move(options));
}

FastMCP& FastMCP::prompt(std::string name,
                         std::function<std::vector<prompts::PromptMessage>(const Json&)> generator,
                         PromptOptions options)
{
    prompts::Prompt p;
    p.name = std::move(name);
    p.version = std::move(options.version);
    p.description = std::move(options.description);
    p.meta = std::move(options.meta);
    p.arguments = std::move(options.arguments);
    p.generator = std::move(generator);
    p.task_support = options.task_support;
    p.tags = std::move(options.tags);
    p.auth = std::move(options.auth);
    prompts_.register_prompt(p);
    if (!options.enabled)
        disable_registered(*this, ComponentRef::of(p));
    return *this;
}

FastMCP& FastMCP::prompt_template(std::string name, std::string template_string,
                                  PromptOptions options)
{
    prompts::Prompt p{std::move(template_string)};
    p.name = std::move(name);
    p.version = std::move(options.version);
    p.description = std::move(options.description);
    p.meta = std::move(options.meta);
    p.arguments = std::move(options.arguments);
    p.task_support = options.task_support;
    p.tags = std::move(options.tags);
    p.auth = std::move(options.auth);
    prompts_.register_prompt(p);
    if (!options.enabled)
        disable_registered(*this, ComponentRef::of(p));
    return *this;
}

FastMCP& FastMCP::resource(std::string uri, std::string name,
                           std::function<resources::ResourceContent(const Json&)> provider,
                           ResourceOptions options)
{
    resources::Resource r;
    r.uri = std::move(uri);
    r.name = std::move(name);
    r.version = std::move(options.version);
    r.description = std::move(options.description);
    r.mime_type = normalize_ui_mime(r.uri, options.mime_type);
    r.title = std::move(options.title);
    r.annotations = std::move(options.annotations);
    r.icons = std::move(options.icons);
    validate_resource_app_config(options.app);
    r.app = std::move(options.app);
    r.provider = std::move(provider);
    r.task_support = options.task_support;
    r.tags = std::move(options.tags);
    r.auth = std::move(options.auth);
    resources_.register_resource(r);
    if (!options.enabled)
        disable_registered(*this, ComponentRef::of(r));
    return *this;
}

FastMCP&
FastMCP::resource_template(std::string uri_template, std::string name,
                           std::function<resources::ResourceContent(const Json& params)> provider,
                           const Json& parameters_schema_or_simple, ResourceTemplateOptions options)
{
    resources::ResourceTemplate templ;
    templ.uri_template = std::move(uri_template);
    templ.name = std::move(name);
    templ.version = std::move(options.version);
    templ.description = std::move(options.description);
    templ.mime_type = normalize_ui_mime(templ.uri_template, options.mime_type);
    templ.title = std::move(options.title);
    templ.annotations = std::move(options.annotations);
    templ.icons = std::move(options.icons);
    validate_resource_app_config(options.app);
    templ.app = std::move(options.app);
    templ.task_support = options.task_support;
    templ.security = std::move(options.security);
    templ.tags = std::move(options.tags);
    templ.auth = std::move(options.auth);
    templ.provider = std::move(provider);

    if (parameters_schema_or_simple.is_object() && parameters_schema_or_simple.empty())
        templ.parameters = build_resource_template_parameters_schema(templ.uri_template);
    else
        templ.parameters = schema_from_schema_or_simple(parameters_schema_or_simple);

    resources_.register_template(templ);
    if (!options.enabled)
        disable_registered(*this, ComponentRef::of(templ));
    return *this;
}

namespace
{
template <typename Slot>
std::shared_ptr<server::SessionStateStore> slot_store(Slot& slot)
{
    std::lock_guard<std::mutex> lock(slot.mutex);
    if (!slot.store)
        slot.store = std::make_shared<server::InMemorySessionStateStore>();
    return slot.store;
}
} // namespace

void FastMCP::set_session_state_store(std::shared_ptr<server::SessionStateStore> store)
{
    std::lock_guard<std::mutex> lock(session_store_->mutex);
    session_store_->store = std::move(store);
}

std::shared_ptr<server::SessionStateStore> FastMCP::session_state_store() const
{
    return slot_store(*session_store_);
}

server::Session FastMCP::user_session() const
{
    return server::user_session(session_state_store());
}

server::Session FastMCP::get_session(const std::string& session_id) const
{
    return server::get_session(session_state_store(), session_id);
}

void FastMCP::add_session_tools()
{
    add_provider(std::make_shared<server::SessionProvider>([slot = session_store_]
                                                           { return slot_store(*slot); }));
}

bool FastMCP::contains_server(const FastMCP* target, std::set<const FastMCP*>& seen) const
{
    if (this == target)
        return true;
    if (!seen.insert(this).second)
        return false;
    for (const auto& child : mounted_)
        if (child.app->contains_server(target, seen))
            return true;
    for (const auto& child : proxy_mounted_)
        if (child.source && child.source->contains_server(target, seen))
            return true;
    return false;
}

void FastMCP::mount(FastMCP& app, const std::string& prefix, bool as_proxy)
{
    mount(app, prefix, as_proxy, std::nullopt);
}

namespace
{
void validate_tool_name_overrides(
    const std::optional<std::unordered_map<std::string, std::string>>& tool_names)
{
    if (!tool_names)
        return;

    std::unordered_set<std::string> seen;
    seen.reserve(tool_names->size());
    for (const auto& [_, value] : *tool_names)
        if (!seen.insert(value).second)
            throw fastmcpp::ValidationError("tool_names values must be unique");
}

using ToolNameOverrides = std::optional<std::unordered_map<std::string, std::string>>;

// A mounted child's middleware runs on the operations delegated to it, as on
// its own server. The pipeline sees a JSON-RPC request naming the child's
// component and answers with an envelope; an error envelope a middleware
// returns becomes an McpError.
Json run_child_pipeline(const FastMCP& child, const std::string& method, Json params,
                        const std::function<Json(const Json& params)>& core)
{
    server::MiddlewareContext ctx;
    ctx.method = method;
    ctx.message = Json{{"jsonrpc", "2.0"}, {"id", "mount"}, {"method", method}, {"params", params}};
    ctx.timestamp = std::chrono::steady_clock::now();
    ctx.request_id = "mount";
    if (method == "tools/call")
        ctx.tool_name = params.value("name", "");
    else if (method == "resources/read")
        ctx.resource_uri = params.value("uri", "");
    else if (method == "prompts/get")
        ctx.prompt_name = params.value("name", "");

    Json response = child.middleware_pipeline()->execute(
        ctx,
        [&core](const server::MiddlewareContext& c)
        {
            return Json{{"jsonrpc", "2.0"},
                        {"id", "mount"},
                        {"result", core(c.message.value("params", Json::object()))}};
        });
    if (response.contains("error") && response["error"].is_object())
    {
        const Json& err = response["error"];
        throw McpError(err.value("code", -32603), err.value("message", std::string("error")),
                       err.value("data", Json()));
    }
    return response.contains("result") ? response["result"] : response;
}

Json invoke_child_tool(const FastMCP& child, const std::string& name, const Json& args,
                       bool enforce_timeout)
{
    if (!child.has_middleware())
        return child.invoke_tool(name, args, enforce_timeout);
    return run_child_pipeline(
        child, "tools/call", Json{{"name", name}, {"arguments", args}},
        [&child, enforce_timeout](const Json& p)
        {
            const std::string tool = p.value("name", "");
            Json schema;
            const auto listing = child.list_all_tools_info();
            if (const auto* info = apps::find_listed_tool(listing, tool))
                if (info->outputSchema)
                    schema = *info->outputSchema;
            const bool wrap = mcp::output_schema_wraps_result(schema);
            return mcp::tool_call_result(
                child.invoke_tool(tool, p.value("arguments", Json::object()), enforce_timeout),
                !schema.is_null(), wrap);
        });
}

// A proxied tool's result as a local tool returns it: its text parsed as JSON
// when it is JSON. An error result becomes an Error with its text.
Json invoke_proxy_tool(const ProxyApp& proxy, const std::string& name, const Json& args,
                       bool enforce_timeout, std::optional<std::string> version = std::nullopt)
{
    auto result = proxy.invoke_tool(name, args, enforce_timeout, std::move(version));
    if (!result.isError && !result.content.empty())
    {
        if (auto* text = std::get_if<client::TextContent>(&result.content[0]))
        {
            try
            {
                return Json::parse(text->text);
            }
            catch (...)
            {
                return text->text;
            }
        }
    }
    else if (result.isError)
    {
        std::string error_msg = "tool error";
        if (!result.content.empty())
            if (auto* text = std::get_if<client::TextContent>(&result.content[0]))
                error_msg = text->text;
        throw Error(error_msg);
    }
    return Json::object();
}

resources::ResourceContent read_child_resource(const FastMCP& child, const std::string& uri,
                                               const Json& params, const util::versions::Pin& pin)
{
    if (!child.has_middleware())
        return child.read_resource(uri, params, pin);
    Json call = params.is_object() ? params : Json::object();
    call["uri"] = child.canonical_resource_uri(uri, pin);
    if (pin)
        call["_meta"]["fastmcp"]["version"] = *pin;
    Json result = run_child_pipeline(
        child, "resources/read", call,
        [&child, &params](const Json& p)
        {
            auto content =
                child.read_resource(p.value("uri", ""), params, util::versions::component_pin(p));
            Json item = {{"uri", content.uri}};
            if (content.mime_type)
                item["mimeType"] = *content.mime_type;
            if (auto* text = std::get_if<std::string>(&content.data))
                item["text"] = *text;
            else
            {
                const auto& bytes = std::get<std::vector<uint8_t>>(content.data);
                item["blob"] =
                    util::pagination::base64_encode(std::string(bytes.begin(), bytes.end()));
            }
            return Json{{"contents", Json::array({item})}};
        });
    resources::ResourceContent out{uri, std::nullopt, std::string()};
    if (result.contains("contents") && result["contents"].is_array() && !result["contents"].empty())
    {
        const Json& item = result["contents"][0];
        out.uri = item.value("uri", uri);
        if (item.contains("mimeType") && item["mimeType"].is_string())
            out.mime_type = item["mimeType"].get<std::string>();
        if (item.contains("blob") && item["blob"].is_string())
        {
            const std::string raw =
                util::pagination::base64_decode(item["blob"].get<std::string>());
            out.data = std::vector<uint8_t>(raw.begin(), raw.end());
        }
        else
            out.data = item.value("text", std::string());
    }
    return out;
}

prompts::PromptResult get_child_prompt(const FastMCP& child, const std::string& name,
                                       const Json& args, const util::versions::Pin& pin)
{
    if (!child.has_middleware())
        return child.get_prompt_result(name, args, pin);
    Json call = {{"name", name}, {"arguments", args}};
    if (pin)
        call["_meta"]["fastmcp"]["version"] = *pin;
    Json result = run_child_pipeline(
        child, "prompts/get", call,
        [&child](const Json& p)
        {
            auto pr =
                child.get_prompt_result(p.value("name", ""), p.value("arguments", Json::object()),
                                        util::versions::component_pin(p));
            Json messages = Json::array();
            for (const auto& m : pr.messages)
                messages.push_back({{"role", m.role}, {"content", m.wire_content()}});
            Json out = {{"messages", messages}};
            if (pr.description)
                out["description"] = *pr.description;
            if (pr.meta)
                out["_meta"] = *pr.meta;
            return out;
        });
    prompts::PromptResult out;
    if (result.contains("description") && result["description"].is_string())
        out.description = result["description"].get<std::string>();
    if (result.contains("_meta"))
        out.meta = result["_meta"];
    for (const auto& m : result.value("messages", Json::array()))
    {
        prompts::PromptMessage msg;
        msg.role = m.value("role", "user");
        if (m.contains("content") && m["content"].is_object())
        {
            if (m["content"].value("type", "") == "resource_link")
                msg.resource_link = m["content"];
            else
                msg.content = m["content"].value("text", "");
        }
        out.messages.push_back(std::move(msg));
    }
    return out;
}

// Renames apply first, then the namespace: foo -> bar under "baz" is baz_bar.
std::string exposed_tool_name(const std::string& child_name, const std::string& prefix,
                              const ToolNameOverrides& tool_names)
{
    std::string local = child_name;
    if (tool_names)
        if (auto it = tool_names->find(child_name); it != tool_names->end())
            local = it->second;
    return prefix.empty() ? local : prefix + "_" + local;
}

// The child's name behind an exposed name, or nullopt when the name is not
// this mount's. A renamed tool is not reachable under its original name.
std::optional<std::string> resolve_mounted_tool_name(const std::string& name,
                                                     const std::string& prefix,
                                                     const ToolNameOverrides& tool_names)
{
    std::string local = name;
    if (!prefix.empty())
    {
        const std::string expected = prefix + "_";
        if (name.compare(0, expected.size(), expected) != 0)
            return std::nullopt;
        local = name.substr(expected.size());
    }
    if (!tool_names)
        return local;
    for (const auto& [original, custom] : *tool_names)
        if (custom == local)
            return original;
    if (tool_names->count(local))
        return std::nullopt;
    return local;
}

// Resolve a request pin only along the mount path of the named tool. Other
// tools consulted by middleware or a nested call keep their default version.
bool names_tool(const FastMCP& root, const std::string& exposed, const FastMCP& owner,
                const std::string& local)
{
    if (&root == &owner)
        return exposed == local;
    for (const auto& mount : root.mounted())
        if (auto child = resolve_mounted_tool_name(exposed, mount.prefix, mount.tool_names))
            if (names_tool(*mount.app, *child, owner, local))
                return true;
    return false;
}

std::optional<std::string> requested_version(const FastMCP& app, const std::string& name)
{
    auto scope = server::current_request_scope();
    if (scope && scope->server && scope->tool_pin &&
        names_tool(*scope->server, scope->tool_pin->first, app, name))
        return scope->tool_pin->second;
    return std::nullopt;
}

bool matches_pin(const FastMCP& app, const tools::Tool& tool, const std::string& name)
{
    const auto pin = requested_version(app, name);
    return !pin || util::versions::compare(tool.version(), pin) == 0;
}

std::optional<std::string> current_pin()
{
    const auto scope = server::current_request_scope();
    if (scope && scope->tool_pin)
        return scope->tool_pin->second;
    return std::nullopt;
}

void advertise_versions(client::ToolInfo& info, std::vector<std::string> versions)
{
    if (versions.empty())
        return;
    if (!info._meta || !info._meta->is_object())
        info._meta = Json::object();
    auto& meta = (*info._meta)["fastmcp"];
    if (!meta.is_object())
        meta = Json::object();
    if (meta.contains("versions") && meta["versions"].is_array())
        for (const auto& v : meta["versions"])
            if (v.is_string())
                versions.push_back(v.get<std::string>());
    std::sort(versions.begin(), versions.end(), util::versions::newer);
    versions.erase(std::unique(versions.begin(), versions.end()), versions.end());
    meta["versions"] = std::move(versions);
}
} // namespace

void FastMCP::mount(FastMCP& app, const std::string& prefix, bool as_proxy,
                    std::optional<std::unordered_map<std::string, std::string>> tool_names)
{
    if (&app == this)
        throw ValidationError("Cannot mount a server onto itself");
    std::set<const FastMCP*> seen;
    if (app.contains_server(this, seen))
        throw ValidationError("Cannot mount a server that would create a cycle");
    validate_tool_name_overrides(tool_names);

    if (as_proxy)
    {
        // Create MCP handler for the app
        auto handler = mcp::make_mcp_handler(app);

        // Create client factory that uses in-process transport
        auto client_factory = [handler]()
        { return client::Client(std::make_unique<client::InProcessMcpTransport>(handler)); };

        // Create ProxyApp wrapper
        auto proxy = std::make_unique<ProxyApp>(client_factory, app.name(), app.version());

        proxy_mounted_.push_back({prefix, std::move(proxy), std::move(tool_names), &app});
    }
    else
    {
        // A mounted server contributes clones of its auto-registering extensions.
        std::vector<std::shared_ptr<server::ServerExtension>> bundled;
        for (const auto& extension : app.extensions())
            if (extension->auto_register())
                bundled.push_back(extension);
        register_bundled_extensions(bundled);
        mounted_.push_back({prefix, &app, std::move(tool_names)});
    }
    // The child's list-change notifications also reach clients listening here.
    app.subscription_node_->link_parent(subscription_node_);
}

void FastMCP::set_cache_hints(int ttl_seconds, const std::string& scope)
{
    if (ttl_seconds <= 0)
        throw ValidationError("cache_ttl must be a positive integer, got " +
                              std::to_string(ttl_seconds));
    if (scope != "public" && scope != "private")
        throw ValidationError("cache_scope must be 'public' or 'private', got '" + scope + "'");
    cache_hints_ = std::make_pair(static_cast<std::int64_t>(ttl_seconds) * 1000, scope);
}

void FastMCP::add_completion_handler(server::CompletionHandler handler)
{
    if (!handler)
        throw ValidationError("completion handler cannot be null");
    completion_handler_ = std::move(handler);
}

void FastMCP::set_subscriptions_listen_enabled(bool enabled)
{
    if (!enabled)
    {
        if (listen_handler_)
            listen_handler_->close();
        listen_handler_.reset();
        subscription_node_->set_bus(nullptr);
        return;
    }
    if (listen_handler_)
        return;
    auto bus = std::make_shared<server::InMemorySubscriptionBus>();
    subscription_node_->set_bus(bus);
    listen_handler_ = std::make_shared<server::ListenHandler>(bus);
}

std::shared_ptr<server::ListenHandler> FastMCP::listen_handler() const
{
    return listen_handler_;
}

std::shared_ptr<server::SubscriptionBus> FastMCP::subscription_bus() const
{
    return subscription_node_->bus();
}

void FastMCP::set_subscription_bus(std::shared_ptr<server::SubscriptionBus> bus)
{
    if (!bus)
        throw ValidationError("subscription bus cannot be null");
    if (listen_handler_)
        listen_handler_->close();
    subscription_node_->set_bus(bus);
    listen_handler_ = std::make_shared<server::ListenHandler>(std::move(bus));
}

void FastMCP::close_listen_streams()
{
    if (listen_handler_)
        listen_handler_->close();
}

void FastMCP::notify_tools_changed()
{
    subscription_node_->publish_list_changed(server::ServerEvent::tools_list_changed());
}

void FastMCP::notify_prompts_changed()
{
    subscription_node_->publish_list_changed(server::ServerEvent::prompts_list_changed());
}

void FastMCP::notify_resources_changed()
{
    subscription_node_->publish_list_changed(server::ServerEvent::resources_list_changed());
}

void FastMCP::notify_resource_updated(const std::string& uri)
{
    subscription_node_->publish_local(server::ServerEvent::resource_updated(uri));
}

namespace
{
tools::Tool tool_from_info(const client::ToolInfo& info, tools::Tool::Fn fn)
{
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
    if (info.execution && info.execution->is_object())
    {
        if (info.execution->contains("taskSupport") && (*info.execution)["taskSupport"].is_string())
            tool.set_task_support(
                task_support_from_string((*info.execution)["taskSupport"].get<std::string>()));
        if (info.execution->value("concurrency", std::string()) == "sequential")
            tool.set_sequential(true);
    }
    if (info._meta && info._meta->is_object())
    {
        Json meta = *info._meta;
        if (meta.contains("fastmcp") && meta["fastmcp"].is_object() &&
            meta["fastmcp"].contains("tags") && meta["fastmcp"]["tags"].is_array())
        {
            std::vector<std::string> tags;
            for (const auto& t : meta["fastmcp"]["tags"])
                if (t.is_string())
                    tags.push_back(t.get<std::string>());
            tool.set_tags(std::move(tags));
        }
        tool.set_meta(std::move(meta));
    }
    return tool;
}

client::ToolInfo info_from_tool(const tools::Tool& tool)
{
    client::ToolInfo info;
    info.name = tool.name();
    info.version = tool.version();
    info.title = tool.title();
    info.description = tool.description();
    info.inputSchema = tool.input_schema();
    if (!tool.output_schema().is_null())
        info.outputSchema = tool.output_schema();
    if (tool.task_support() != TaskSupport::Forbidden || tool.sequential())
    {
        Json execution = Json::object();
        if (tool.task_support() != TaskSupport::Forbidden)
            execution["taskSupport"] = to_string(tool.task_support());
        if (tool.sequential())
            execution["concurrency"] = "sequential";
        info.execution = execution;
    }
    info.icons = tool.icons();
    info.annotations = tool.annotations();
    if (tool.meta() && tool.meta()->is_object())
        info._meta = *tool.meta();
    if (!tool.tags().empty())
    {
        if (!info._meta)
            info._meta = Json::object();
        if (!info._meta->contains("fastmcp") || !(*info._meta)["fastmcp"].is_object())
            (*info._meta)["fastmcp"] = Json::object();
        (*info._meta)["fastmcp"]["tags"] = tool.tags();
    }
    if (tool.app() && !tool.app()->empty())
        info.app = *tool.app();
    return info;
}
} // namespace

void FastMCP::add_transform(std::shared_ptr<providers::transforms::Transform> transform)
{
    if (!transform)
        throw ValidationError("transform cannot be null");
    const std::size_t below = transforms_.size();
    transform->on_attach([this, below]() { return tools_through(below); });
    transforms_.push_back(std::move(transform));
}

std::vector<tools::Tool> FastMCP::aggregated_tools() const
{
    std::vector<tools::Tool> out;
    for (const auto& info : list_aggregated_tools_info(false))
    {
        const std::string name = info.name;
        out.push_back(tool_from_info(info, [this, name](const Json& args)
                                     { return invoke_aggregated_tool(name, args, true); }));
    }
    return out;
}

std::vector<tools::Tool> FastMCP::tools_through(std::size_t count) const
{
    providers::transforms::ListToolsNext chain = [this]() { return aggregated_tools(); };
    for (std::size_t i = 0; i < count && i < transforms_.size(); ++i)
    {
        auto transform = transforms_[i];
        auto next = chain;
        chain = [transform, next]() { return transform->list_tools(next); };
    }
    auto result = chain();
    result.erase(std::remove_if(result.begin(), result.end(),
                                [](const tools::Tool& t) { return t.is_hidden(); }),
                 result.end());
    return result;
}

std::optional<tools::Tool> FastMCP::transformed_tool(const std::string& name) const
{
    providers::transforms::GetToolNext chain =
        [this](const std::string& tool_name) -> std::optional<tools::Tool>
    {
        for (auto& tool : aggregated_tools())
            if (tool.name() == tool_name)
                return tool;
        return std::nullopt;
    };
    for (const auto& transform : transforms_)
    {
        auto next = chain;
        chain = [transform, next](const std::string& tool_name)
        { return transform->get_tool(tool_name, next); };
    }
    auto tool = chain(name);
    if (tool && tool->is_hidden())
        return std::nullopt;
    return tool;
}

std::vector<client::ToolInfo> FastMCP::list_all_tools_info(bool include_shadowed) const
{
    std::vector<client::ToolInfo> out;
    if (transforms_.empty())
        out = list_aggregated_tools_info(include_shadowed);
    else
        for (const auto& tool : tools_through(transforms_.size()))
            out.push_back(info_from_tool(tool));
    out.erase(std::remove_if(out.begin(), out.end(), [this](const client::ToolInfo& info)
                             { return !component_enabled(tool_ref(info)); }),
              out.end());
    return out;
}

Json FastMCP::invoke_tool(const std::string& name, const Json& args, bool enforce_timeout,
                          std::optional<std::string> version) const
{
    if (version)
    {
        auto scope = std::make_shared<server::RequestScope>();
        if (auto current = server::current_request_scope())
            *scope = *current;
        scope->server = this;
        scope->tool_pin.emplace(name, *version);
        if (!scope->meta)
            scope->meta = Json::object();
        (*scope->meta)["fastmcp"]["version"] = *version;
        server::RequestScopeGuard guard(scope);
        if (!find_tool_info(name))
            throw NotFoundError("Tool version not found: " + name);
        return invoke_tool(name, args, enforce_timeout);
    }
    if (!tool_enabled(name))
        throw NotFoundError("tool not found: " + name);
    if (transforms_.empty())
        return invoke_aggregated_tool(name, args, enforce_timeout);
    if (auto tool = transformed_tool(name))
        return tool->invoke(args, enforce_timeout);
    // A name the transforms do not resolve may still be a hashed app address.
    if (apps::parse_hashed_backend_name(name))
        return invoke_aggregated_tool(name, args, enforce_timeout);
    throw NotFoundError("tool not found: " + name);
}

std::optional<client::ToolInfo> FastMCP::find_tool_info(const std::string& name) const
{
    const auto listing = list_all_tools_info();
    if (const auto* info = apps::find_listed_tool(listing, name))
        return *info;
    if (transforms_.empty())
        return std::nullopt;
    // A tool a server-level transform leaves unlisted but callable.
    if (auto tool = transformed_tool(name))
    {
        auto info = info_from_tool(*tool);
        if (component_enabled(tool_ref(info)))
            return info;
    }
    return std::nullopt;
}

bool FastMCP::tool_enabled(const std::string& name) const
{
    if (!has_visibility_rules())
        return true;
    std::vector<client::ToolInfo> candidates;
    if (transforms_.empty())
    {
        for (auto& info : list_aggregated_tools_info(true))
            if (info.name == name)
                candidates.push_back(std::move(info));
    }
    else if (auto tool = transformed_tool(name))
        candidates.push_back(info_from_tool(*tool));
    // A name nothing lists here (a hashed app address) is judged where it resolves.
    if (candidates.empty())
        return true;
    return std::any_of(candidates.begin(), candidates.end(), [this](const client::ToolInfo& info)
                       { return component_enabled(tool_ref(info)); });
}

std::string FastMCP::canonical_resource_uri(std::string uri, util::versions::Pin pin) const
{
    // A concrete resource owns its exact spelling, even when hidden. Only
    // template matches can change the target of a read.
    std::unordered_set<std::string> seen;
    while (seen.insert(uri).second)
    {
        auto start = uri.find("://");
        if (uri.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~/",
                start == std::string::npos ? 0 : start + 3) == std::string::npos ||
            resources_.has(uri))
            break;
        std::optional<std::string> target;
        if (auto local = resources_.match_template(uri, pin, template_allowed); local)
            target = local->first->forward_uri(uri);
        if (!target)
        {
            for (const auto& provider : providers_)
                if (provider->has_resource_ignoring_visibility(uri))
                    return uri;
            for (const auto& provider : providers_)
                if (auto templ = provider->get_resource_template_transformed(uri, pin);
                    templ && template_allowed(*templ))
                {
                    target = templ->forward_uri(uri);
                    if (target)
                        break;
                }
        }
        if (!target)
            for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
            {
                if (!has_resource_prefix(uri, it->prefix))
                    continue;
                const auto child = strip_resource_prefix(uri, it->prefix);
                auto resolved = it->app->canonical_resource_uri(child, pin);
                if (resolved != child)
                {
                    target = add_resource_prefix(resolved, it->prefix);
                    break;
                }
            }
        if (!target || seen.count(*target))
            break;
        uri = std::move(*target);
    }
    return uri;
}

bool FastMCP::may_read_resource(const std::string& requested) const
{
    if (!middleware_)
        return true;
    const auto uri = canonical_resource_uri(requested);
    server::MiddlewareContext ctx;
    ctx.method = "resources/read";
    ctx.message = Json{{"method", "resources/read"}, {"params", {{"uri", uri}}}};
    ctx.resource_uri = uri;
    ctx.server = this;
    ctx.timestamp = std::chrono::steady_clock::now();
    try
    {
        for (const auto& mw : middleware_->middlewares())
            mw->check_resource_access(ctx);
    }
    catch (const AuthorizationError&)
    {
        return false;
    }
    return true;
}

void FastMCP::add_provider(std::shared_ptr<providers::Provider> provider)
{
    if (!provider)
        throw ValidationError("provider cannot be null");
    register_bundled_extensions(provider->required_extensions());
    providers_.push_back(std::move(provider));
}

void FastMCP::register_bundled_extensions(
    const std::vector<std::shared_ptr<server::ServerExtension>>& bundled)
{
    for (const auto& extension : bundled)
    {
        if (!extension)
            continue;
        const std::string identifier = extension->identifier();
        server::validate_extension_identifier(identifier, "ServerExtension");
        if (has_extension(identifier))
            continue; // the first registration (explicit or automatic) wins
        if (!extension->auto_register())
            throw std::invalid_argument(
                "Extension '" + identifier +
                "' bundled with a provider does not allow automatic registration. Register it "
                "explicitly with add_extension() or override auto_register() to return true.");
        auto clone = extension->clone();
        if (!clone || clone == extension || clone->identifier() != identifier)
            throw std::invalid_argument(
                "clone() must return a separate extension with the same identifier.");
        install_extension(std::move(clone));
        auto_extensions_.insert(identifier);
    }
}

void FastMCP::add_extension(std::shared_ptr<server::ServerExtension> extension)
{
    if (!extension)
        throw std::invalid_argument("add_extension requires a non-null extension");
    const std::string identifier = extension->identifier();
    server::validate_extension_identifier(identifier, "ServerExtension");
    if (has_extension(identifier) && !auto_extensions_.count(identifier))
        throw std::invalid_argument("An extension with identifier '" + identifier +
                                    "' is already registered.");
    // Explicit registration replaces a provider-bundled one with the same identifier.
    install_extension(std::move(extension));
    auto_extensions_.erase(identifier);
}

void FastMCP::install_extension(std::shared_ptr<server::ServerExtension> extension)
{
    const std::string identifier = extension->identifier();
    if (extension->server_ != nullptr && extension->server_ != this)
        throw std::invalid_argument("Extension '" + identifier +
                                    "' is already bound to another server. Use a separate "
                                    "instance for each server.");
    auto predecessor = std::find_if(extensions_.begin(), extensions_.end(),
                                    [&](const auto& e) { return e->identifier() == identifier; });

    // methods() may depend on server(), so bind first and roll back on failure.
    FastMCP* previous = extension->server_;
    extension->server_ = this;
    try
    {
        auto bindings = extension->methods();
        for (const auto& binding : bindings)
        {
            auto it = extension_methods_.find(binding.method);
            if (it != extension_methods_.end() &&
                extension_method_owner_[binding.method] != identifier)
                throw std::invalid_argument("Cannot register extension '" + identifier +
                                            "': method '" + binding.method +
                                            "' is already registered.");
        }
        // Remove the methods of the registration being replaced.
        for (auto it = extension_method_owner_.begin(); it != extension_method_owner_.end();)
            if (it->second == identifier)
            {
                extension_methods_.erase(it->first);
                it = extension_method_owner_.erase(it);
            }
            else
                ++it;
        for (auto& binding : bindings)
        {
            // Read the key before moving: the right operand of `=` is evaluated first.
            const std::string method = binding.method;
            extension_methods_[method] =
                std::make_shared<const server::MethodBinding>(std::move(binding));
            extension_method_owner_[method] = identifier;
        }
    }
    catch (...)
    {
        extension->server_ = previous;
        throw;
    }
    if (predecessor != extensions_.end())
        *predecessor = std::move(extension);
    else
        extensions_.push_back(std::move(extension));
}

const server::MethodBinding* FastMCP::extension_method(const std::string& method) const
{
    auto it = extension_methods_.find(method);
    return it == extension_methods_.end() ? nullptr : it->second.get();
}

bool FastMCP::has_extension(const std::string& identifier) const
{
    for (const auto& extension : extensions_)
        if (extension->identifier() == identifier)
            return true;
    return false;
}

void FastMCP::add_middleware(std::shared_ptr<server::Middleware> mw)
{
    if (!mw)
        throw ValidationError("middleware cannot be null");
    if (!middleware_)
        middleware_ = std::make_shared<server::MiddlewarePipeline>();
    middleware_->add(std::move(mw));
}

bool FastMCP::has_middleware() const
{
    return middleware_ && !middleware_->empty();
}

FastMCP& FastMCP::add_custom_route(CustomRoute route)
{
    if (route.path.empty() || route.path.front() != '/')
        throw ValidationError("CustomRoute.path must start with '/' (got '" + route.path + "')");
    if (!route.handler)
        throw ValidationError("CustomRoute.handler is required");

    route.method = util::http::normalize_custom_route_method(std::move(route.method));

    // Re-registering the same (method, path) replaces the previous entry.
    for (auto& existing : custom_routes_)
    {
        if (existing.method == route.method && existing.path == route.path)
        {
            existing = std::move(route);
            return *this;
        }
    }
    custom_routes_.push_back(std::move(route));
    return *this;
}

namespace
{
std::string join_route_path(const std::string& prefix, const std::string& path)
{
    if (prefix.empty())
        return path;
    std::string p = prefix.front() == '/' ? prefix : "/" + prefix;
    if (!p.empty() && p.back() == '/')
        p.pop_back();
    return p + path;
}
} // namespace

std::vector<CustomRoute> FastMCP::all_custom_routes() const
{
    std::vector<CustomRoute> result = custom_routes_;
    for (const auto& mounted : mounted_)
    {
        if (!mounted.app)
            continue;
        for (const auto& child : mounted.app->all_custom_routes())
        {
            CustomRoute prefixed = child;
            prefixed.path = join_route_path(mounted.prefix, child.path);
            // First-registration wins: skip duplicates already produced by the
            // parent's own list.
            bool dup = false;
            for (const auto& existing : result)
            {
                if (existing.method == prefixed.method && existing.path == prefixed.path)
                {
                    dup = true;
                    break;
                }
            }
            if (!dup)
                result.push_back(std::move(prefixed));
        }
    }
    return result;
}

// =========================================================================
// Prefix Utilities
// =========================================================================

std::string FastMCP::add_prefix(const std::string& name, const std::string& prefix)
{
    if (prefix.empty())
        return name;
    return prefix + "_" + name;
}

std::pair<std::string, std::string> FastMCP::strip_prefix(const std::string& name)
{
    auto pos = name.find('_');
    if (pos == std::string::npos)
        return {"", name};
    return {name.substr(0, pos), name.substr(pos + 1)};
}

std::string FastMCP::add_resource_prefix(const std::string& uri, const std::string& prefix)
{
    if (prefix.empty())
        return uri;

    // Use path format: "resource://prefix/path" -> "resource://prefix/original_path"
    // Find the :// separator
    auto scheme_end = uri.find("://");
    if (scheme_end == std::string::npos)
        return uri;

    std::string scheme = uri.substr(0, scheme_end);
    std::string path = uri.substr(scheme_end + 3);

    // Insert prefix at start of path
    return scheme + "://" + prefix + "/" + path;
}

std::string FastMCP::strip_resource_prefix(const std::string& uri, const std::string& prefix)
{
    if (prefix.empty())
        return uri;

    auto scheme_end = uri.find("://");
    if (scheme_end == std::string::npos)
        return uri;

    std::string scheme = uri.substr(0, scheme_end);
    std::string path = uri.substr(scheme_end + 3);

    // Check if path starts with prefix/
    std::string prefix_with_slash = prefix + "/";
    if (path.substr(0, prefix_with_slash.size()) == prefix_with_slash)
        return scheme + "://" + path.substr(prefix_with_slash.size());

    return uri;
}

bool FastMCP::has_resource_prefix(const std::string& uri, const std::string& prefix)
{
    if (prefix.empty())
        return true; // Empty prefix matches everything

    // A hostless URI (urn:thing) is listed unprefixed, so it reverses to itself.
    auto scheme_end = uri.find("://");
    if (scheme_end == std::string::npos)
        return true;

    std::string path = uri.substr(scheme_end + 3);
    std::string prefix_with_slash = prefix + "/";

    return path.substr(0, prefix_with_slash.size()) == prefix_with_slash;
}

// =========================================================================
// Aggregated Lists
// =========================================================================

std::vector<std::pair<std::string, const tools::Tool*>> FastMCP::list_all_tools() const
{
    std::vector<std::pair<std::string, const tools::Tool*>> result;
    std::unordered_map<std::string, std::size_t> slots;

    provider_tools_cache_.clear();

    auto add_tool = [&](std::string name, const tools::Tool* tool)
    {
        if (tool && (!matches_pin(*this, *tool, name) || !tool_allowed(*tool, name)))
            return;
        if (tool)
        {
            auto ref = ComponentRef::of(*tool);
            ref.name = name;
            if (!component_enabled(ref))
                return;
        }
        auto [it, inserted] = slots.emplace(name, result.size());
        if (inserted)
            result.emplace_back(std::move(name), tool);
        else if (tool && result[it->second].second &&
                 util::versions::newer(tool->version(), result[it->second].second->version()))
            result[it->second].second = tool;
    };

    // Add local tools first
    for (const auto& name : tools_.list_names())
        for (const auto& entry : tools_.versions(name))
            add_tool(name, &entry.second);

    // Add tools from providers
    for (const auto& provider : providers_)
    {
        for (const auto& tool : provider->list_tools_transformed(current_pin()))
        {
            provider_tools_cache_.push_back(tool);
            add_tool(tool.name(), &provider_tools_cache_.back());
        }
    }

    // Add tools from directly mounted apps (in reverse order for precedence)
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        const auto& mounted = *it;
        auto child_tools = mounted.app->list_all_tools();

        for (const auto& [child_name, tool] : child_tools)
        {
            std::string prefixed_name = child_name;
            prefixed_name = exposed_tool_name(child_name, mounted.prefix, mounted.tool_names);
            add_tool(prefixed_name, tool);
        }
    }

    // Add tools from proxy-mounted apps
    // Note: We return nullptr for tool pointer since proxy tools are accessed via client
    // The caller should use list_all_tools_info() for full tool information
    for (auto it = proxy_mounted_.rbegin(); it != proxy_mounted_.rend(); ++it)
    {
        const auto& proxy_mount = *it;
        auto proxy_tools = proxy_mount.proxy->list_all_tools();

        for (const auto& tool_info : proxy_tools)
        {
            std::string prefixed_name = tool_info.name;
            prefixed_name =
                exposed_tool_name(tool_info.name, proxy_mount.prefix, proxy_mount.tool_names);
            // We can't return a pointer for proxy tools, so we add a placeholder
            // This is a limitation - users should prefer list_all_tools_info() for full access
            add_tool(prefixed_name, nullptr);
        }
    }

    return result;
}

std::vector<client::ToolInfo> FastMCP::list_all_tools_info() const
{
    return list_all_tools_info(false);
}

std::vector<client::ToolInfo> FastMCP::list_aggregated_tools_info(bool include_shadowed) const
{
    std::vector<client::ToolInfo> result;
    auto maybe_dereference_schema = [this](const Json& schema) -> Json
    {
        if (!dereference_schemas_)
            return schema;
        if (!util::schema::contains_ref(schema))
            return schema;
        return util::schema::dereference_refs(schema);
    };
    auto normalize_tool_info_schemas = [&](client::ToolInfo& info)
    {
        info.inputSchema = maybe_dereference_schema(info.inputSchema);
        if (info.outputSchema && !info.outputSchema->is_null())
            *info.outputSchema = maybe_dereference_schema(*info.outputSchema);
    };

    auto append_tool_info = [&](const tools::Tool& tool, const std::string& name)
    {
        client::ToolInfo info;
        info.name = name;
        info.version = tool.version();
        info.inputSchema = maybe_dereference_schema(tool.input_schema());
        info.title = tool.title();
        info.description = tool.description();
        auto out_schema = tool.output_schema();
        if (!out_schema.is_null())
            info.outputSchema = maybe_dereference_schema(out_schema);
        if (tool.task_support() != TaskSupport::Forbidden || tool.sequential())
        {
            Json execution = Json::object();
            if (tool.task_support() != TaskSupport::Forbidden)
                execution["taskSupport"] = to_string(tool.task_support());
            if (tool.sequential())
                execution["concurrency"] = "sequential";
            info.execution = execution;
        }
        info.icons = tool.icons();
        info.annotations = tool.annotations();
        if (tool.meta() && tool.meta()->is_object())
            info._meta = *tool.meta();
        if (!tool.tags().empty())
        {
            if (!info._meta || !info._meta->is_object())
                info._meta = Json::object();
            if (!(*info._meta).contains("fastmcp") || !(*info._meta)["fastmcp"].is_object())
                (*info._meta)["fastmcp"] = Json::object();
            (*info._meta)["fastmcp"]["tags"] = tool.tags();
        }
        if (tool.app() && !tool.app()->empty())
        {
            info.app = *tool.app();
            if (!info._meta || !info._meta->is_object())
                info._meta = Json::object();
            (*info._meta)["ui"] = *tool.app();
        }
        apps::rewrite_tool_meta_for_wire(info);
        normalize_tool_info_schemas(info);
        result.push_back(info);
    };

    auto candidate = [&](const tools::Tool& tool)
    {
        if (matches_pin(*this, tool, tool.name()) && tool_allowed(tool, tool.name()) &&
            component_enabled(ComponentRef::of(tool)))
            append_tool_info(tool, tool.name());
    };
    for (const auto& name : tools_.list_names())
        for (const auto& entry : tools_.versions(name))
            candidate(entry.second);
    for (const auto& provider : providers_)
        for (const auto& tool : provider->list_tools_transformed(current_pin()))
            candidate(tool);

    // Add tools from directly mounted apps
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        const auto& mounted = *it;
        auto child_tools = mounted.app->list_all_tools_info(true);

        for (auto& tool_info : child_tools)
        {
            tool_info.name = exposed_tool_name(tool_info.name, mounted.prefix, mounted.tool_names);
            normalize_tool_info_schemas(tool_info);
            if (component_enabled(tool_ref(tool_info)))
                result.push_back(tool_info);
        }
    }

    // Add tools from proxy-mounted apps
    for (auto it = proxy_mounted_.rbegin(); it != proxy_mounted_.rend(); ++it)
    {
        const auto& proxy_mount = *it;
        auto proxy_tools = proxy_mount.proxy->list_all_tools();

        for (auto& tool_info : proxy_tools)
        {
            tool_info.name =
                exposed_tool_name(tool_info.name, proxy_mount.prefix, proxy_mount.tool_names);
            if (auto pin = requested_version(*this, tool_info.name);
                pin && util::versions::compare(tool_info.version, pin) != 0)
            {
                tool_info = util::versions::resolve_advertised(tool_info, pin);
                if (util::versions::compare(tool_info.version, pin) != 0)
                    continue;
                tool_info.outputSchema.reset();
            }
            normalize_tool_info_schemas(tool_info);
            if (component_enabled(tool_ref(tool_info)))
                result.push_back(tool_info);
        }
    }

    if (include_shadowed)
        return result;

    std::unordered_map<std::string, std::vector<std::string>> advertised;
    for (const auto& info : result)
        for (const auto& version : util::versions::advertised_versions(info._meta))
            advertised[info.name].push_back(version);
    std::vector<client::ToolInfo> selected;
    for (auto& group : util::versions::dedupe_with_versions(
             result, [](const auto& info) { return info.name; },
             [](const auto& info) { return info.version; }))
    {
        if (auto it = advertised.find(group.item.name); it != advertised.end())
            group.available_versions.insert(group.available_versions.end(), it->second.begin(),
                                            it->second.end());
        advertise_versions(group.item, std::move(group.available_versions));
        selected.push_back(std::move(group.item));
    }
    return selected;
}

std::vector<resources::Resource> FastMCP::list_all_resources(util::versions::Pin pin,
                                                             bool all_versions) const
{
    std::vector<resources::Resource> result;

    auto add_resource = [&](const resources::Resource& res)
    {
        if (!util::versions::accepts(res.version, pin) || !resource_allowed(res) ||
            !component_enabled(ComponentRef::of(res)))
            return;
        result.push_back(res);
    };

    // Add local resources first
    for (const auto& res : resources_.list())
        add_resource(res);

    // Add resources from providers
    for (const auto& provider : providers_)
        for (const auto& res : provider->list_resources_transformed(pin))
            add_resource(res);

    // Add resources from directly mounted apps
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        const auto& mounted = *it;
        auto child_resources = mounted.app->list_all_resources(pin, true);

        for (auto& res : child_resources)
        {
            // Create copy with prefixed URI
            resources::Resource prefixed_res = res;
            prefixed_res.uri = add_resource_prefix(res.uri, mounted.prefix);
            add_resource(prefixed_res);
        }
    }

    // Add resources from proxy-mounted apps
    for (auto it = proxy_mounted_.rbegin(); it != proxy_mounted_.rend(); ++it)
    {
        const auto& proxy_mount = *it;
        auto proxy_resources = proxy_mount.proxy->list_all_resources();

        for (const auto& res_info : proxy_resources)
        {
            // Create Resource from ResourceInfo
            resources::Resource res;
            res.uri = add_resource_prefix(res_info.uri, proxy_mount.prefix);
            res.name = res_info.name;
            if (res_info.description)
                res.description = *res_info.description;
            if (res_info.mimeType)
                res.mime_type = *res_info.mimeType;
            if (res_info.app && !res_info.app->empty())
                res.app = *res_info.app;
            else if (res_info._meta && res_info._meta->contains("ui") &&
                     (*res_info._meta)["ui"].is_object())
                res.app = (*res_info._meta)["ui"].get<fastmcpp::AppConfig>();
            // Note: provider is not set - reading goes through invoke_tool routing
            res.version = util::versions::resolve_advertised(res_info, pin).version;
            res.available_versions = util::versions::advertised_versions(res_info._meta);
            add_resource(res);
        }
    }

    for (auto& res : synthesize_prefab_resources())
        result.push_back(std::move(res));

    if (all_versions)
        return result;
    return util::versions::collapse(result, [](const auto& item) { return item.uri; });
}

std::vector<resources::ResourceTemplate> FastMCP::list_all_templates(util::versions::Pin pin,
                                                                     bool all_versions) const
{
    std::vector<resources::ResourceTemplate> result;
    auto maybe_dereference_schema = [this](const Json& schema) -> Json
    {
        if (!dereference_schemas_)
            return schema;
        if (!util::schema::contains_ref(schema))
            return schema;
        return util::schema::dereference_refs(schema);
    };

    auto add_template = [&](const resources::ResourceTemplate& templ)
    {
        if (!util::versions::accepts(templ.version, pin) || !template_allowed(templ) ||
            !component_enabled(ComponentRef::of(templ)))
            return;
        resources::ResourceTemplate normalized = templ;
        if (!normalized.parameters.is_null())
            normalized.parameters = maybe_dereference_schema(normalized.parameters);
        result.push_back(std::move(normalized));
    };

    // Add local templates first
    for (const auto& templ : resources_.list_templates())
        add_template(templ);

    // Add templates from providers
    for (const auto& provider : providers_)
        for (const auto& templ : provider->list_resource_templates_transformed(pin))
            add_template(templ);

    // Add templates from directly mounted apps
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        const auto& mounted = *it;
        auto child_templates = mounted.app->list_all_templates(pin, true);

        for (auto& templ : child_templates)
        {
            // Create copy with prefixed URI template
            resources::ResourceTemplate prefixed_templ = templ;
            prefixed_templ.uri_template = add_resource_prefix(templ.uri_template, mounted.prefix);
            prefixed_templ.parse();
            add_template(prefixed_templ);
        }
    }

    // Add templates from proxy-mounted apps
    for (auto it = proxy_mounted_.rbegin(); it != proxy_mounted_.rend(); ++it)
    {
        const auto& proxy_mount = *it;
        auto proxy_templates = proxy_mount.proxy->list_all_resource_templates();

        for (const auto& templ_info : proxy_templates)
        {
            // Create ResourceTemplate from client::ResourceTemplate
            resources::ResourceTemplate templ;
            templ.uri_template = add_resource_prefix(templ_info.uriTemplate, proxy_mount.prefix);
            templ.name = templ_info.name;
            templ.parse();
            if (templ_info.description)
                templ.description = *templ_info.description;
            if (templ_info.mimeType)
                templ.mime_type = *templ_info.mimeType;
            if (templ_info.title)
                templ.title = *templ_info.title;
            if (templ_info.parameters)
                templ.parameters = *templ_info.parameters;
            if (templ_info.annotations)
                templ.annotations = *templ_info.annotations;
            if (templ_info.icons)
                templ.icons = *templ_info.icons;
            if (templ_info.app && !templ_info.app->empty())
                templ.app = *templ_info.app;
            else if (templ_info._meta && templ_info._meta->contains("ui") &&
                     (*templ_info._meta)["ui"].is_object())
                templ.app = (*templ_info._meta)["ui"].get<fastmcpp::AppConfig>();
            templ.version = util::versions::resolve_advertised(templ_info, pin).version;
            templ.available_versions = util::versions::advertised_versions(templ_info._meta);
            add_template(templ);
        }
    }

    if (all_versions)
        return result;
    return util::versions::collapse(result, [](const auto& item) { return item.uri_template; });
}

std::vector<prompts::Prompt> FastMCP::list_prompt_components(util::versions::Pin pin,
                                                             bool all_versions) const
{
    std::vector<prompts::Prompt> result;
    auto add_prompt = [&](const prompts::Prompt& prompt)
    {
        if (util::versions::accepts(prompt.version, pin) && prompt_allowed(prompt, prompt.name) &&
            component_enabled(ComponentRef::of(prompt)))
            result.push_back(prompt);
    };

    for (const auto& prompt : prompts_.list())
        add_prompt(prompt);
    for (const auto& provider : providers_)
        for (const auto& prompt : provider->list_prompts_transformed(pin))
            add_prompt(prompt);
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
        for (auto& prompt : it->app->list_prompt_components(pin, true))
        {
            prompt.name = add_prefix(prompt.name, it->prefix);
            add_prompt(prompt);
        }
    for (auto it = proxy_mounted_.rbegin(); it != proxy_mounted_.rend(); ++it)
        for (const auto& info : it->proxy->list_all_prompts())
        {
            prompts::Prompt prompt;
            prompt.name = add_prefix(info.name, it->prefix);
            prompt.description = info.description;
            prompt.version = util::versions::resolve_advertised(info, pin).version;
            prompt.available_versions = util::versions::advertised_versions(info._meta);
            add_prompt(prompt);
        }
    if (all_versions)
        return result;
    return util::versions::collapse(result, [](const auto& item) { return item.name; });
}

std::vector<std::pair<std::string, const prompts::Prompt*>>
FastMCP::list_all_prompts(util::versions::Pin pin) const
{
    std::vector<std::pair<std::string, const prompts::Prompt*>> result;
    provider_prompts_cache_.clear();
    for (auto& prompt : list_prompt_components(pin))
    {
        provider_prompts_cache_.push_back(std::move(prompt));
        const auto& stored = provider_prompts_cache_.back();
        result.emplace_back(stored.name, &stored);
    }
    return result;
}

// =========================================================================
// Routing
// =========================================================================

// A resource link a mounted tool returns points into the child's URI space, so it
// gets the same namespace its resources are listed under.
void FastMCP::namespace_resource_links(Json& result, const std::string& prefix)
{
    Json* blocks = nullptr;
    if (result.is_array())
        blocks = &result;
    else if (result.is_object() && result.contains("content") && result["content"].is_array())
        blocks = &result["content"];
    else if (result.is_object() && result.value("type", "") == "resource_link")
    {
        if (result.contains("uri") && result["uri"].is_string())
            result["uri"] = add_resource_prefix(result["uri"].get<std::string>(), prefix);
        return;
    }
    if (!blocks)
        return;
    for (auto& block : *blocks)
        if (block.is_object() && block.value("type", "") == "resource_link" &&
            block.contains("uri") && block["uri"].is_string())
            block["uri"] = add_resource_prefix(block["uri"].get<std::string>(), prefix);
}

Json FastMCP::invoke_aggregated_tool(const std::string& name, const Json& args,
                                     bool enforce_timeout) const
{
    // A later mount or a provider may own the highest visible version.
    // Carry that choice into nested middleware and the selected child.
    if (!requested_version(*this, name) &&
        (!providers_.empty() || !mounted_.empty() || !proxy_mounted_.empty()))
    {
        for (const auto& info : list_aggregated_tools_info(false))
            if (info.name == name && info.version)
            {
                auto scope = std::make_shared<server::RequestScope>();
                if (auto current = server::current_request_scope())
                    *scope = *current;
                scope->server = this;
                scope->tool_pin.emplace(name, *info.version);
                server::RequestScopeGuard guard(scope);
                return invoke_aggregated_tool(name, args, enforce_timeout);
            }
    }
    // Try local tools first; one the caller may not use is absent to it
    if (tools_.has(name))
        for (const auto& entry : tools_.versions(name))
        {
            const auto& tool = entry.second;
            if (matches_pin(*this, tool, name) && tool_allowed(tool, name) &&
                component_enabled(ComponentRef::of(tool)))
                return tool.invoke(args, enforce_timeout);
        }

    // Check provider tools
    for (const auto& provider : providers_)
    {
        auto tool = provider->get_tool_transformed(name, requested_version(*this, name));
        if (tool && matches_pin(*this, *tool, name) && tool_allowed(*tool, name) &&
            component_enabled(ComponentRef::of(*tool)))
            return tool->invoke(args, enforce_timeout);
        if (!tool || tool->version())
            for (const auto& candidate : provider->list_tools_transformed(current_pin()))
                if (candidate.name() == name && matches_pin(*this, candidate, name) &&
                    tool_allowed(candidate, name) && component_enabled(ComponentRef::of(candidate)))
                    return candidate.invoke(args, enforce_timeout);
    }

    // Check directly mounted apps (in reverse order - last mounted takes precedence)
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        const auto& mounted = *it;

        auto resolved = resolve_mounted_tool_name(name, mounted.prefix, mounted.tool_names);
        if (!resolved)
            continue;
        const std::string& try_name = *resolved;

        try
        {
            Json result = invoke_child_tool(*mounted.app, try_name, args, enforce_timeout);
            if (!mounted.prefix.empty())
                namespace_resource_links(result, mounted.prefix);
            return result;
        }
        catch (const NotFoundError&)
        {
            // Continue to next mounted app
        }
    }

    // Check proxy-mounted apps
    for (auto it = proxy_mounted_.rbegin(); it != proxy_mounted_.rend(); ++it)
    {
        const auto& proxy_mount = *it;

        auto resolved = resolve_mounted_tool_name(name, proxy_mount.prefix, proxy_mount.tool_names);
        if (!resolved)
            continue;
        const std::string& try_name = *resolved;

        try
        {
            return invoke_proxy_tool(*proxy_mount.proxy, try_name, args, enforce_timeout,
                                     requested_version(*this, name));
        }
        catch (const NotFoundError&)
        {
            // Continue to next proxy mount
        }
        catch (const Error& e)
        {
            // Check if it's a "not found" type error
            std::string msg = e.what();
            if (msg.find("not found") != std::string::npos ||
                msg.find("Unknown tool") != std::string::npos)
                continue;
            throw;
        }
    }

    if (auto hashed = apps::parse_hashed_backend_name(name))
        if (auto invoker = find_tool_by_hash(hashed->first, hashed->second))
            return (*invoker)(args, enforce_timeout);

    throw NotFoundError("tool not found: " + name);
}

std::optional<FastMCP::ToolInvoker> FastMCP::find_tool_by_hash(const std::string& digest,
                                                               const std::string& local) const
{
    // Each source answers at most one tool. The identity names no mount point,
    // so one app composed twice is two sources claiming it: ambiguous.
    std::vector<ToolInvoker> matches;
    auto ambiguous = [&](std::size_t count)
    {
        return Error("Ambiguous app tool '" + local + "': " + std::to_string(count) +
                     " components share the identity '" + digest +
                     "'. The same app is composed more than once, so this call cannot be "
                     "routed to a single tool.");
    };
    auto pick = [&](const std::vector<tools::Tool>& candidates)
    {
        std::optional<tools::Tool> best;
        std::set<std::string> names;
        for (const auto& tool : candidates)
        {
            if (!tool_allowed(tool, tool.name()) || !component_enabled(ComponentRef::of(tool)) ||
                !apps::is_app_tool_with_identity(apps::effective_meta(tool), digest))
                continue;
            names.insert(tool.name());
            if (!best || util::versions::compare(tool.version(), best->version()) > 0)
                best = tool;
        }
        if (names.size() > 1)
            throw ambiguous(names.size());
        if (best)
            matches.push_back([tool = std::move(*best)](const Json& args, bool enforce_timeout)
                              { return tool.invoke(args, enforce_timeout); });
    };

    std::vector<tools::Tool> local_tools;
    for (const auto& tool_name : tools_.list_names())
        for (const auto& entry : tools_.versions(tool_name))
            local_tools.push_back(entry.second);
    pick(local_tools);
    for (const auto& provider : providers_)
        pick(provider->list_tools_transformed());

    const std::string hashed = "__" + digest + "_" + local;
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        const FastMCP* child = it->app;
        if (!child->find_tool_by_hash(digest, local))
            continue;
        const std::string prefix = it->prefix;
        matches.push_back(
            [child, prefix, hashed](const Json& args, bool enforce_timeout)
            {
                Json result = invoke_child_tool(*child, hashed, args, enforce_timeout);
                if (!prefix.empty())
                    namespace_resource_links(result, prefix);
                return result;
            });
    }

    for (auto it = proxy_mounted_.rbegin(); it != proxy_mounted_.rend(); ++it)
    {
        std::set<std::string> names;
        for (const auto& info : it->proxy->list_all_tools())
            if (apps::is_app_tool_with_identity(apps::effective_meta(info), digest))
                names.insert(info.name);
        if (names.size() > 1)
            throw ambiguous(names.size());
        if (names.empty())
            continue;
        const ProxyApp* proxy = it->proxy.get();
        const std::string remote = *names.begin();
        matches.push_back([proxy, remote](const Json& args, bool enforce_timeout)
                          { return invoke_proxy_tool(*proxy, remote, args, enforce_timeout); });
    }

    if (matches.size() > 1)
        throw ambiguous(matches.size());
    if (matches.empty())
        return std::nullopt;
    return matches.front();
}

void FastMCP::collect_prefab_tools(std::vector<std::pair<std::string, Json>>& out) const
{
    auto consider = [&](const tools::Tool& tool, const std::string& name)
    {
        if (!tool_allowed(tool, name) || !component_enabled(ComponentRef::of(tool)))
            return;
        Json meta = apps::effective_meta(tool);
        if (apps::is_prefab_tool(meta))
            out.emplace_back(name, std::move(meta));
    };
    for (const auto& name : tools_.list_names())
        consider(tools_.get(name), name);
    for (const auto& provider : providers_)
        for (const auto& tool : provider->list_tools_transformed())
            consider(tool, tool.name());
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        std::vector<std::pair<std::string, Json>> child;
        it->app->collect_prefab_tools(child);
        for (auto& [name, meta] : child)
            out.emplace_back(exposed_tool_name(name, it->prefix, it->tool_names), std::move(meta));
    }
}

std::vector<resources::Resource> FastMCP::synthesize_prefab_resources() const
{
    std::vector<std::pair<std::string, Json>> prefab_tools;
    collect_prefab_tools(prefab_tools);
    std::vector<resources::Resource> out;
    std::unordered_set<std::string> seen;
    for (const auto& [name, meta] : prefab_tools)
    {
        auto renderer = apps::build_renderer_resource(meta);
        if (seen.insert(renderer.uri).second)
            out.push_back(apps::renderer_resource(renderer, renderer.uri));
    }
    return out;
}

std::optional<resources::Resource> FastMCP::synthesize_prefab_resource(const std::string& uri) const
{
    auto digest = apps::parse_hashed_resource_uri(uri);
    if (!digest && uri.rfind("ui://prefab/renderer/", 0) != 0)
        return std::nullopt;
    std::vector<std::pair<std::string, Json>> prefab_tools;
    collect_prefab_tools(prefab_tools);
    for (const auto& [name, meta] : prefab_tools)
    {
        auto renderer = apps::build_renderer_resource(meta);
        if (digest && apps::prefab_tool_hash(meta, name) == *digest)
            return apps::renderer_resource(renderer, uri);
        if (renderer.uri == uri)
            return apps::renderer_resource(renderer, uri);
    }
    return std::nullopt;
}

resources::ResourceContent FastMCP::read_resource(const std::string& requested, const Json& params,
                                                  util::versions::Pin pin) const
{
    if (!pin)
        pin = util::versions::component_pin(params);
    const auto uri = canonical_resource_uri(requested, pin);
    if (!resource_enabled(uri, pin))
        throw HiddenResourceError("Unknown resource: " + uri);
    if (auto renderer = synthesize_prefab_resource(uri))
        return renderer->provider(params);

    // Select across sources before routing, without bypassing mounted middleware.
    bool concrete = false;
    util::versions::Pin selected;
    if (!mounted_.empty() || !providers_.empty() || !proxy_mounted_.empty())
    {
        for (const auto& res : list_all_resources(pin))
            if (res.uri == uri)
            {
                concrete = true;
                selected = res.version;
                break;
            }
        if (!concrete)
        {
            for (const auto& templ : list_all_templates(pin))
                if (templ.match(uri) && util::versions::newer(templ.version, selected))
                    selected = templ.version;
        }
    }
    // A hidden concrete resource must never fall through to a matching template.
    if (!concrete && selected && resources_.has(uri, pin) &&
        !resources_.find(uri, pin, resource_allowed))
        throw HiddenResourceError("Unknown resource: " + uri);
    if (selected)
        pin = selected;
    const auto allowed = [&](const resources::Resource& res)
    {
        return (!selected || res.version == selected) && resource_allowed(res) &&
               component_enabled(ComponentRef::of(res));
    };
    const auto allowed_template = [&](const resources::ResourceTemplate& templ)
    {
        return !concrete && (!selected || templ.version == selected) && template_allowed(templ) &&
               component_enabled(ComponentRef::of(templ));
    };
    if ((selected ? resources_.exact(uri, selected) != nullptr : resources_.has(uri, pin)) &&
        !resources_.find(uri, pin, allowed))
        throw HiddenResourceError("Unknown resource: " + uri);
    try
    {
        return resources_.read(uri, params, allowed_template, pin, allowed);
    }
    catch (const ResourceSecurityError&)
    {
        if (uri != requested)
            throw ResourceSecurityError("Unknown resource: '" + requested + "'");
        throw;
    }
    catch (const NotFoundError&)
    {
        // Fall through to check mounted apps
    }

    // Check provider resources: concrete resources first. One that exists but is hidden is
    // NotFound and must not fall through to a template (or later provider) matching the URI.
    for (const auto& provider : providers_)
    {
        auto res = provider->get_resource_transformed(uri, pin);
        if (res)
        {
            if (selected && res->version != selected)
                continue;
            if (!allowed(*res))
                throw HiddenResourceError("Unknown resource: " + uri);
            if (res->provider)
            {
                auto content = res->provider(params);
                if (!content.mime_type)
                    content.mime_type = res->mime_type;
                return content;
            }
            return resources::ResourceContent{uri, res->mime_type, std::string{}};
        }
        if (provider->has_resource_ignoring_visibility(uri, pin))
            throw HiddenResourceError("Unknown resource: " + uri);
    }

    for (const auto& provider : providers_)
    {
        if (concrete)
            break;
        auto templ = provider->get_resource_template_transformed(uri, pin);
        if (templ)
        {
            auto match_params = templ->match(uri);
            if (!match_params || !allowed_template(*templ))
                continue;
            templ->enforce_security(*match_params, uri, resource_security());

            // Matched values are string-typed; coerce them per-param against the
            // template's parameter schema.
            Json merged_params = templ->build_typed_params(*match_params, uri);
            for (const auto& [key, value] : params.items())
                merged_params[key] = value;

            if (templ->provider)
                return templ->provider(merged_params);
            return resources::ResourceContent{uri, templ->mime_type, std::string{}};
        }
    }

    // Check directly mounted apps. Their templated reads are screened against
    // this server's default as well as the child's own.
    resources::ResourceSecurityScope security_scope(resource_security(), uri);
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        const auto& mounted = *it;

        if (!mounted.prefix.empty())
        {
            // Check if URI has the right prefix
            if (!has_resource_prefix(uri, mounted.prefix))
                continue;

            // Strip prefix for child lookup
            std::string child_uri = strip_resource_prefix(uri, mounted.prefix);

            try
            {
                return read_child_resource(*mounted.app, child_uri, params, pin);
            }
            catch (const HiddenResourceError&)
            {
                throw; // hidden in the child: not found, and no fall-through
            }
            catch (const ResourceSecurityError&)
            {
                throw;
            }
            catch (const NotFoundError&)
            {
                // Continue to next mounted app
            }
        }
        else
        {
            // No prefix - try direct lookup
            try
            {
                return read_child_resource(*mounted.app, uri, params, pin);
            }
            catch (const HiddenResourceError&)
            {
                throw;
            }
            catch (const ResourceSecurityError&)
            {
                throw;
            }
            catch (const NotFoundError&)
            {
                // Continue
            }
        }
    }

    // Check proxy-mounted apps
    for (auto it = proxy_mounted_.rbegin(); it != proxy_mounted_.rend(); ++it)
    {
        const auto& proxy_mount = *it;

        std::string try_uri = uri;
        if (!proxy_mount.prefix.empty())
        {
            if (!has_resource_prefix(uri, proxy_mount.prefix))
                continue;
            try_uri = strip_resource_prefix(uri, proxy_mount.prefix);
        }

        try
        {
            auto result = proxy_mount.proxy->read_resource(try_uri, pin);
            if (!result.contents.empty())
            {
                // Convert ReadResourceResult to ResourceContent
                const auto& content = result.contents[0];
                if (auto* text_res = std::get_if<client::TextResourceContent>(&content))
                {
                    resources::ResourceContent rc;
                    rc.uri = uri;
                    rc.mime_type = text_res->mimeType.value_or("text/plain");
                    rc.data = text_res->text;
                    return rc;
                }
                else if (auto* blob_res = std::get_if<client::BlobResourceContent>(&content))
                {
                    // Decode base64 blob
                    resources::ResourceContent rc;
                    rc.uri = uri;
                    rc.mime_type = blob_res->mimeType.value_or("application/octet-stream");

                    // Simple base64 decode
                    static const std::string base64_chars =
                        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                    std::vector<uint8_t> decoded;
                    int val = 0, valb = -8;
                    for (char c : blob_res->blob)
                    {
                        if (c == '=')
                            break;
                        auto pos = base64_chars.find(c);
                        if (pos == std::string::npos)
                            continue;
                        val = (val << 6) + static_cast<int>(pos);
                        valb += 6;
                        if (valb >= 0)
                        {
                            decoded.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
                            valb -= 8;
                        }
                    }
                    rc.data = decoded;
                    return rc;
                }
            }
        }
        catch (const NotFoundError&)
        {
            // Continue to next proxy mount
        }
        catch (const Error& e)
        {
            std::string msg = e.what();
            if (msg.find("not found") != std::string::npos)
                continue;
            throw;
        }
    }

    throw NotFoundError("resource not found: " + uri);
}

std::vector<prompts::PromptMessage> FastMCP::get_prompt(const std::string& name, const Json& args,
                                                        util::versions::Pin pin) const
{
    return get_prompt_result(name, args, pin).messages;
}

prompts::PromptResult FastMCP::get_prompt_result(const std::string& name, const Json& args,
                                                 util::versions::Pin pin) const
{
    util::versions::Pin selected;
    if (has_visibility_rules() || !providers_.empty() || !mounted_.empty() ||
        !proxy_mounted_.empty())
    {
        bool visible = false;
        for (const auto& prompt : list_prompt_components(pin))
            if (prompt.name == name)
            {
                visible = true;
                selected = prompt.version;
                break;
            }
        if (!visible && has_visibility_rules())
        {
            IgnoreVisibility ignore;
            for (const auto& prompt : list_prompt_components(pin))
                if (prompt.name == name)
                    throw NotFoundError("prompt not found: " + name);
        }
    }
    if (selected)
        pin = selected;
    const auto allowed = [&](const prompts::Prompt& p)
    {
        return (!selected || p.version == selected) && prompt_allowed(p, name) &&
               component_enabled(ComponentRef::of(p));
    };
    if (auto prompt = prompts_.find(name, pin, allowed))
    {
        prompts::PromptResult out;
        if (prompt->generator)
            out.messages = prompt->generator(args);
        else
            out.messages = {prompts::PromptMessage{"user", prompt->template_string()}};
        out.description = prompt->description;
        out.meta = prompt->meta;
        return out;
    }

    // Check provider prompts
    for (const auto& provider : providers_)
    {
        auto prompt = provider->get_prompt_transformed(name, pin);
        if (!prompt || !allowed(*prompt))
            continue;

        prompts::PromptResult out;
        out.description = prompt->description;
        out.meta = prompt->meta;
        if (prompt->generator)
            out.messages = prompt->generator(args);
        else
            out.messages = {prompts::PromptMessage{"user", prompt->template_string()}};
        return out;
    }

    // Check directly mounted apps
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        const auto& mounted = *it;

        std::string try_name = name;
        if (!mounted.prefix.empty())
        {
            // Check if name has the right prefix
            std::string expected_prefix = mounted.prefix + "_";
            if (name.substr(0, expected_prefix.size()) != expected_prefix)
                continue;

            // Strip prefix for child lookup
            try_name = name.substr(expected_prefix.size());
        }

        try
        {
            auto result = get_child_prompt(*mounted.app, try_name, args, pin);
            for (auto& msg : result.messages)
                if (msg.resource_link)
                    namespace_resource_links(*msg.resource_link, mounted.prefix);
            return result;
        }
        catch (const NotFoundError&)
        {
            // Continue to next mounted app
        }
    }

    // Check proxy-mounted apps
    for (auto it = proxy_mounted_.rbegin(); it != proxy_mounted_.rend(); ++it)
    {
        const auto& proxy_mount = *it;

        std::string try_name = name;
        if (!proxy_mount.prefix.empty())
        {
            std::string expected_prefix = proxy_mount.prefix + "_";
            if (name.substr(0, expected_prefix.size()) != expected_prefix)
                continue;
            try_name = name.substr(expected_prefix.size());
        }

        try
        {
            auto result = proxy_mount.proxy->get_prompt(try_name, args, pin);

            prompts::PromptResult out;
            out.description = result.description;
            out.meta = result._meta;

            // Convert GetPromptResult to vector<PromptMessage>
            for (const auto& pm : result.messages)
            {
                prompts::PromptMessage msg;
                msg.role = (pm.role == client::Role::Assistant) ? "assistant" : "user";

                // Extract text content (best-effort)
                if (!pm.content.empty())
                {
                    if (auto* text = std::get_if<client::TextContent>(&pm.content[0]))
                        msg.content = text->text;
                    else if (auto* link = std::get_if<client::ResourceLinkContent>(&pm.content[0]))
                    {
                        msg.resource_link = link->link;
                        namespace_resource_links(*msg.resource_link, proxy_mount.prefix);
                    }
                }

                out.messages.push_back(std::move(msg));
            }
            return out;
        }
        catch (const NotFoundError&)
        {
            // Continue to next proxy mount
        }
        catch (const Error& e)
        {
            std::string msg = e.what();
            if (msg.find("not found") != std::string::npos ||
                msg.find("Unknown prompt") != std::string::npos)
                continue;
            throw;
        }
    }

    throw NotFoundError("prompt not found: " + name);
}

FastMCP& FastMCP::tool(std::string name, const Json& input_schema_or_simple, tools::Tool::Fn fn)
{
    return tool(std::move(name), input_schema_or_simple, std::move(fn), ToolOptions{});
}

FastMCP& FastMCP::tool(std::string name, tools::Tool::Fn fn)
{
    return tool(std::move(name), std::move(fn), ToolOptions{});
}

FastMCP& FastMCP::prompt(std::string name,
                         std::function<std::vector<prompts::PromptMessage>(const Json&)> generator)
{
    return prompt(std::move(name), std::move(generator), PromptOptions{});
}

FastMCP& FastMCP::prompt_template(std::string name, std::string template_string)
{
    return prompt_template(std::move(name), std::move(template_string), PromptOptions{});
}

FastMCP& FastMCP::resource(std::string uri, std::string name,
                           std::function<resources::ResourceContent(const Json&)> provider)
{
    return resource(std::move(uri), std::move(name), std::move(provider), ResourceOptions{});
}

FastMCP&
FastMCP::resource_template(std::string uri_template, std::string name,
                           std::function<resources::ResourceContent(const Json& params)> provider,
                           const Json& parameters_schema_or_simple)
{
    return resource_template(std::move(uri_template), std::move(name), std::move(provider),
                             parameters_schema_or_simple, ResourceTemplateOptions{});
}

} // namespace fastmcpp

namespace fastmcpp
{

using providers::transforms::ComponentFilter;
using providers::transforms::ComponentKind;
using providers::transforms::ComponentRef;
using providers::transforms::VisibilityRule;

namespace
{
constexpr const char* kVisibilityRulesSuffix = ":_visibility_rules";

std::string visibility_rules_key(const std::string& scope)
{
    return std::string("visibility:") + scope + kVisibilityRulesSuffix;
}

std::shared_ptr<const server::RequestScope> require_scope(const char* action)
{
    auto scope = server::current_request_scope();
    if (!scope)
        throw std::runtime_error(std::string(action) +
                                 " needs a request being served: session visibility rules are "
                                 "scoped to the client of a request.");
    return scope;
}

std::string require_scope_key(const server::RequestScope& scope)
{
    auto key = server::session_scope_key(scope);
    if (!key)
        throw std::runtime_error(
            "Session visibility rules are scoped to a client, and this unauthenticated request "
            "carries no client identity: MCP 2026-07-28 HTTP connections have no session. Add "
            "authentication to the server to scope rules to each user.");
    return *key;
}
} // namespace

FastMCP& FastMCP::enable(const ComponentFilter& filter, bool only)
{
    visibility_->enable(filter, only);
    return *this;
}

FastMCP& FastMCP::disable(const ComponentFilter& filter)
{
    visibility_->disable(filter);
    return *this;
}

std::vector<VisibilityRule> FastMCP::visibility_rules() const
{
    return visibility_->rules();
}

std::vector<VisibilityRule> FastMCP::session_visibility_rules() const
{
    auto scope = server::current_request_scope();
    if (!scope || scope->server != this)
        return {};
    auto key = server::session_scope_key(*scope);
    if (!key)
        return {};
    auto stored = session_state_store()->get(visibility_rules_key(*key));
    std::vector<VisibilityRule> rules;
    if (stored && stored->is_array())
        for (const auto& rule : *stored)
            rules.push_back(VisibilityRule::from_json(rule));
    return rules;
}

void FastMCP::save_session_rules(std::vector<VisibilityRule> rules,
                                 const std::optional<std::set<ComponentKind>>& kinds) const
{
    auto scope = require_scope("Changing session visibility");
    const std::string key = visibility_rules_key(require_scope_key(*scope));
    Json stored = Json::array();
    for (const auto& rule : rules)
        stored.push_back(rule.to_json());
    session_state_store()->put(key, stored);

    auto notify = [&](const char* method)
    {
        Json notification = {{"jsonrpc", "2.0"}, {"method", method}};
        if (server::send_request_notification(notification))
            return;
        if (scope->session)
            scope->session->send_notification(method);
    };
    auto affects = [&](ComponentKind kind) { return !kinds || kinds->count(kind) > 0; };
    if (affects(ComponentKind::Tool))
        notify("notifications/tools/list_changed");
    if (affects(ComponentKind::Resource) || affects(ComponentKind::Template))
        notify("notifications/resources/list_changed");
    if (affects(ComponentKind::Prompt))
        notify("notifications/prompts/list_changed");
}

namespace
{
std::vector<VisibilityRule> with_rule(std::vector<VisibilityRule> rules,
                                      const ComponentFilter& filter, bool enabled)
{
    VisibilityRule rule;
    static_cast<ComponentFilter&>(rule) = filter;
    if (rule.components && rule.components->empty())
        rule.components.reset();
    rule.enabled = enabled;
    rules.push_back(std::move(rule));
    return rules;
}

std::optional<std::set<ComponentKind>> kinds_of(const ComponentFilter& filter)
{
    if (filter.components && !filter.components->empty())
        return filter.components;
    return std::nullopt;
}
} // namespace

void FastMCP::enable_components(const ComponentFilter& filter) const
{
    require_scope_key(*require_scope("enable_components"));
    save_session_rules(with_rule(session_visibility_rules(), filter, true), kinds_of(filter));
}

void FastMCP::disable_components(const ComponentFilter& filter) const
{
    require_scope_key(*require_scope("disable_components"));
    save_session_rules(with_rule(session_visibility_rules(), filter, false), kinds_of(filter));
}

void FastMCP::reset_visibility() const
{
    save_session_rules({}, std::nullopt);
}

bool FastMCP::has_visibility_rules() const
{
    if (t_ignore_visibility > 0)
        return false;
    if (!visibility_->rules().empty())
        return true;
    return !session_visibility_rules().empty();
}

bool FastMCP::component_enabled(const ComponentRef& component) const
{
    if (t_ignore_visibility > 0)
        return true;
    bool enabled = providers::transforms::rules_enable(visibility_->rules(), component);
    return providers::transforms::rules_enable(session_visibility_rules(), component, enabled);
}

std::vector<std::pair<std::string, const prompts::Prompt*>>
FastMCP::list_prompts_ignoring_visibility() const
{
    IgnoreVisibility ignore;
    return list_all_prompts();
}

bool FastMCP::resource_enabled(const std::string& uri, util::versions::Pin pin) const
{
    if (!has_visibility_rules())
        return true;
    std::vector<resources::Resource> resources;
    std::vector<resources::ResourceTemplate> templates;
    {
        IgnoreVisibility ignore;
        resources = list_all_resources(pin, true);
        templates = list_all_templates(pin, true);
    }
    bool listed = false;
    for (const auto& res : resources)
        if (res.uri == uri)
        {
            listed = true;
            if (component_enabled(ComponentRef::of(res)))
                return true;
        }
    if (listed)
        return false;
    for (auto& templ : templates)
    {
        bool matched = templ.match(uri).has_value();
        if (!matched)
        {
            templ.parse();
            matched = templ.match(uri).has_value();
        }
        if (matched)
        {
            listed = true;
            if (component_enabled(ComponentRef::of(templ)))
                return true;
        }
    }
    return !listed;
}

} // namespace fastmcpp

namespace fastmcpp
{

FastMCP::Lifespan FastMCP::Lifespan::operator|(Lifespan other) const
{
    Lifespan left = *this;
    Lifespan composed;
    composed.startup = [left, other](FastMCP& app)
    {
        Json merged = left.startup ? left.startup(app) : Json::object();
        if (!merged.is_object())
            merged = Json::object();
        Json right;
        try
        {
            right = other.startup ? other.startup(app) : Json::object();
        }
        catch (...)
        {
            if (left.teardown)
                left.teardown(app, merged);
            throw;
        }
        if (right.is_object())
            for (auto it = right.begin(); it != right.end(); ++it)
                merged[it.key()] = it.value();
        return merged;
    };
    composed.teardown = [left, other](FastMCP& app, const Json& result)
    {
        std::exception_ptr first;
        try
        {
            if (other.teardown)
                other.teardown(app, result);
        }
        catch (...)
        {
            first = std::current_exception();
        }
        if (left.teardown)
            left.teardown(app, result);
        if (first)
            std::rethrow_exception(first);
    };
    return composed;
}

void FastMCP::set_lifespan(Lifespan lifespan)
{
    std::lock_guard<std::mutex> lock(lifespan_->mutex);
    if (lifespan_->running || lifespan_->transitioning)
        throw std::logic_error("set_lifespan: the lifespan is running");
    lifespan_->lifespan = std::move(lifespan);
}

void FastMCP::start_lifespan()
{
    acquire_lifespan(false);
}
void FastMCP::stop_lifespan()
{
    release_lifespan();
}

void FastMCP::acquire_lifespan(bool shared)
{
    std::optional<Lifespan> lifespan;
    {
        std::unique_lock<std::mutex> lock(lifespan_->mutex);
        lifespan_->ready.wait(lock, [&] { return !lifespan_->transitioning; });
        if (lifespan_->running)
        {
            if (shared)
                ++lifespan_->users;
            return;
        }
        lifespan = lifespan_->lifespan;
        lifespan_->transitioning = true;
    }
    std::size_t started_children = 0;
    server::EventsExtension* workers = nullptr;
    try
    {
        for (; started_children < mounted_.size(); ++started_children)
            mounted_[started_children].app->acquire_lifespan(true);
        for (const auto& extension : extensions())
            if ((workers = dynamic_cast<server::EventsExtension*>(extension.get())))
            {
                workers->start_workers();
                break;
            }
        Json result = lifespan && lifespan->startup ? lifespan->startup(*this) : Json::object();
        std::lock_guard<std::mutex> lock(lifespan_->mutex);
        lifespan_->result = result.is_object() ? result : Json::object();
        lifespan_->users = 1;
        lifespan_->running = true;
        lifespan_->transitioning = false;
        lifespan_->ready.notify_all();
    }
    catch (...)
    {
        if (workers)
            workers->stop_workers();
        for (std::size_t i = started_children; i > 0; --i)
            try
            {
                mounted_[i - 1].app->release_lifespan();
            }
            catch (...)
            { /* Preserve the startup exception. */
            }
        std::lock_guard<std::mutex> lock(lifespan_->mutex);
        lifespan_->running = false;
        lifespan_->transitioning = false;
        lifespan_->ready.notify_all();
        throw;
    }
}

void FastMCP::release_lifespan()
{
    std::optional<Lifespan> lifespan;
    Json result;
    {
        std::unique_lock<std::mutex> lock(lifespan_->mutex);
        lifespan_->ready.wait(lock, [&] { return !lifespan_->transitioning; });
        if (!lifespan_->running || --lifespan_->users != 0)
            return;
        lifespan = lifespan_->lifespan;
        result = lifespan_->result;
        lifespan_->transitioning = true;
    }
    for (const auto& extension : extensions())
        if (auto* workers = dynamic_cast<server::EventsExtension*>(extension.get()))
            workers->stop_workers();
    std::exception_ptr first;
    try
    {
        if (lifespan && lifespan->teardown)
            lifespan->teardown(*this, result);
    }
    catch (...)
    {
        first = std::current_exception();
    }
    for (auto it = mounted_.rbegin(); it != mounted_.rend(); ++it)
    {
        try
        {
            it->app->release_lifespan();
        }
        catch (...)
        {
            if (!first)
                first = std::current_exception();
        }
    }
    {
        std::lock_guard<std::mutex> lock(lifespan_->mutex);
        lifespan_->running = false;
        lifespan_->transitioning = false;
        lifespan_->ready.notify_all();
        lifespan_->result = Json::object();
    }
    if (first)
        std::rethrow_exception(first);
}

bool FastMCP::lifespan_running() const
{
    std::lock_guard<std::mutex> lock(lifespan_->mutex);
    return lifespan_->running;
}

Json FastMCP::lifespan_result() const
{
    std::lock_guard<std::mutex> lock(lifespan_->mutex);
    return lifespan_->running ? lifespan_->result : Json::object();
}

} // namespace fastmcpp
