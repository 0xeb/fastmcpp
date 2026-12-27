#include "fastmcpp/mcp/handler.hpp"

#include "../internal/pystr.hpp"
#include "fastmcpp/app.hpp"
#include "fastmcpp/apps/config.hpp"
#include "fastmcpp/mcp/dual_era.hpp"
#include "fastmcpp/mcp/input_required.hpp"
#include "fastmcpp/mcp/subscriptions.hpp"
#include "fastmcpp/mcp/tasks.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/proxy.hpp"
#include "fastmcpp/server/extension.hpp"
#include "fastmcpp/server/middleware_pipeline.hpp"
#include "fastmcpp/server/request_scope.hpp"
#include "fastmcpp/server/sse_server.hpp"
#include "fastmcpp/server/tasks_extension.hpp"
#include "fastmcpp/telemetry.hpp"
#include "fastmcpp/util/pagination.hpp"
#include "fastmcpp/version.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <functional>
#include <iomanip>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fastmcpp::mcp
{

// MCP spec error codes (SEP-compliant)
static constexpr int kJsonRpcMethodNotFound = -32601;
static constexpr int kJsonRpcInvalidParams = -32602;
static constexpr int kJsonRpcInternalError = -32603;
// Resource not found is INVALID_PARAMS on every era (SEP-2164); -32002 is retired.
static constexpr int kMcpResourceNotFound = -32602;
static constexpr int kMcpToolTimeout = -32000;
static constexpr const char* kUiExtensionId = "io.modelcontextprotocol/ui";

static fastmcpp::Json merge_meta_with_ui(const std::optional<fastmcpp::Json>& meta,
                                         const std::optional<fastmcpp::AppConfig>& app)
{
    fastmcpp::Json merged = meta && meta->is_object() ? *meta : fastmcpp::Json::object();
    if (app && !app->empty())
        merged["ui"] = *app;
    return merged;
}

static void attach_meta_ui(fastmcpp::Json& entry, const std::optional<fastmcpp::AppConfig>& app,
                           const std::optional<fastmcpp::Json>& meta = std::nullopt)
{
    fastmcpp::Json merged = merge_meta_with_ui(meta, app);
    if (!merged.empty())
        entry["_meta"] = std::move(merged);
}

// Component `_meta.fastmcp`: always present, carrying the sorted tags and the
// component's version when it has one. A user-supplied `_meta.fastmcp` is kept
// (minus `_`-prefixed internal keys), with tags/version taking precedence.
static void attach_fastmcp_meta(fastmcpp::Json& entry, const std::optional<std::string>& version,
                                std::vector<std::string> tags = {})
{
    fastmcpp::Json fastmcp_meta = fastmcpp::Json::object();
    if (entry.contains("_meta") && entry["_meta"].is_object() &&
        entry["_meta"].contains("fastmcp") && entry["_meta"]["fastmcp"].is_object())
    {
        for (const auto& [key, value] : entry["_meta"]["fastmcp"].items())
            if (key.empty() || key.front() != '_')
                fastmcp_meta[key] = value;
    }
    std::sort(tags.begin(), tags.end());
    tags.erase(std::unique(tags.begin(), tags.end()), tags.end());
    fastmcp_meta["tags"] = tags;
    if (version)
        fastmcp_meta["version"] = *version;
    else
        fastmcp_meta.erase("version");
    if (!entry.contains("_meta") || !entry["_meta"].is_object())
        entry["_meta"] = fastmcpp::Json::object();
    entry["_meta"]["fastmcp"] = std::move(fastmcp_meta);
}

static Json prompt_listing_entry(const prompts::Prompt& prompt)
{
    Json entry = {{"name", prompt.name}};
    if (prompt.description)
        entry["description"] = *prompt.description;
    for (const auto& arg : prompt.arguments)
    {
        Json argument = {{"name", arg.name}, {"required", arg.required}};
        if (arg.description)
            argument["description"] = *arg.description;
        entry["arguments"].push_back(std::move(argument));
    }
    attach_fastmcp_meta(entry, prompt.version, prompt.tags);
    if (!prompt.available_versions.empty())
        entry["_meta"]["fastmcp"]["versions"] = prompt.available_versions;
    return entry;
}

// Tags a remote component carries in `_meta.fastmcp.tags`.
static std::vector<std::string> meta_tags(const std::optional<fastmcpp::Json>& meta)
{
    std::vector<std::string> out;
    if (!meta || !meta->is_object() || !meta->contains("fastmcp"))
        return out;
    const auto& fm = (*meta)["fastmcp"];
    if (!fm.is_object() || !fm.contains("tags") || !fm["tags"].is_array())
        return out;
    for (const auto& t : fm["tags"])
        if (t.is_string())
            out.push_back(t.get<std::string>());
    return out;
}

// Inject FastMCP::experimental_capabilities() into the `capabilities` block on `initialize`.
// The object is propagated verbatim so servers can advertise protocol extensions.
static void advertise_experimental(fastmcpp::Json& capabilities, const FastMCP& app)
{
    const auto& exp = app.experimental_capabilities();
    if (exp && exp->is_object() && !exp->empty())
        capabilities["experimental"] = *exp;
}

static std::string normalize_resource_uri(std::string uri)
{
    while (uri.size() > 1 && !uri.empty() && uri.back() == '/')
        uri.pop_back();
    return uri;
}

static std::optional<fastmcpp::AppConfig> find_resource_app_config(const FastMCP& app,
                                                                   const std::string& uri)
{
    const std::string normalized = normalize_resource_uri(uri);
    for (const auto& resource : app.list_all_resources())
    {
        if (!resource.app || resource.app->empty())
            continue;
        if (normalize_resource_uri(resource.uri) == normalized)
            return resource.app;
    }

    for (const auto& templ : app.list_all_templates())
    {
        if (!templ.app || templ.app->empty())
            continue;
        if (templ.match(normalized).has_value())
            return templ.app;
    }
    if (auto renderer = app.synthesize_prefab_resource(uri); renderer && renderer->app)
        return renderer->app;
    return std::nullopt;
}

static void attach_resource_content_meta_ui(fastmcpp::Json& content_json, const FastMCP& app,
                                            const std::string& request_uri)
{
    auto app_cfg = find_resource_app_config(app, request_uri);
    if (!app_cfg)
        return;
    fastmcpp::Json meta = content_json.contains("_meta") && content_json["_meta"].is_object()
                              ? content_json["_meta"]
                              : fastmcpp::Json::object();
    meta["ui"] = *app_cfg;
    if (!meta.empty())
        content_json["_meta"] = std::move(meta);
}

static void advertise_ui_extension(fastmcpp::Json& capabilities)
{
    if (!capabilities.contains("extensions") || !capabilities["extensions"].is_object())
        capabilities["extensions"] = fastmcpp::Json::object();
    capabilities["extensions"][kUiExtensionId] = fastmcpp::Json::object();
}

static void inject_client_extensions_meta(fastmcpp::Json& args,
                                          const fastmcpp::server::ServerSession& session)
{
    auto caps = session.capabilities();
    if (!caps.contains("extensions") || !caps["extensions"].is_object())
        return;
    if (!args.contains("_meta") || !args["_meta"].is_object())
        args["_meta"] = fastmcpp::Json::object();
    args["_meta"]["client_extensions"] = caps["extensions"];
}

// Registered extensions are advertised on the sessionless era only: the
// handshake-era capability schema has no `extensions` field and the SDK strips
// it there, so a handshake client cannot negotiate one.
static fastmcpp::Json jsonrpc_error(const fastmcpp::Json& id, int code, const std::string& message);

static void advertise_extensions(fastmcpp::Json& capabilities, const FastMCP& app,
                                 const fastmcpp::Json& params)
{
    if (app.extensions().empty() || era_of_request(params) != protocol::Era::Modern)
        return;
    if (!capabilities.contains("extensions") || !capabilities["extensions"].is_object())
        capabilities["extensions"] = fastmcpp::Json::object();
    for (const auto& extension : app.extensions())
        capabilities["extensions"][extension->identifier()] = extension->settings();
}

static fastmcpp::Json mcp_error_response(const fastmcpp::Json& id, const fastmcpp::McpError& e)
{
    fastmcpp::Json error = {{"code", e.code()}, {"message", e.what()}};
    if (!e.data().is_null())
        error["data"] = e.data();
    return fastmcpp::Json{
        {"jsonrpc", "2.0"}, {"id", id.is_null() ? fastmcpp::Json() : id}, {"error", error}};
}

static std::optional<std::string> tool_version_pin(const Json& params)
{
    if (!params.contains("_meta") || !params["_meta"].contains("fastmcp"))
        return std::nullopt;
    const auto& meta = params["_meta"]["fastmcp"];
    if (!meta.contains("version") || meta["version"].is_null())
        return std::nullopt;
    const auto& pin = meta["version"];
    return pin.is_string() ? pin.get<std::string>() : pin.dump();
}

static bool version_matches(const Json& params, const std::optional<client::ToolInfo>& tool)
{
    const auto pin = tool_version_pin(params);
    return !pin || (tool && util::versions::compare(tool->version, pin) == 0);
}

static fastmcpp::Json server_info_json(const FastMCP& app)
{
    fastmcpp::Json info = {{"name", app.name()}, {"version", app.version()}};
    if (app.description())
        info["description"] = *app.description();
    if (app.website_url())
        info["websiteUrl"] = *app.website_url();
    if (app.icons())
    {
        fastmcpp::Json icons_array = fastmcpp::Json::array();
        for (const auto& icon : *app.icons())
        {
            fastmcpp::Json icon_json;
            to_json(icon_json, icon);
            icons_array.push_back(icon_json);
        }
        info["icons"] = icons_array;
    }
    return info;
}

// On the sessionless era change notifications ride subscriptions/listen only,
// so listChanged/subscribe say whether it is served (DualEraHandler keeps them).
static void advertise_listen(fastmcpp::Json& capabilities, const FastMCP& app,
                             const fastmcpp::Json& params)
{
    if (!app.listen_handler() || era_of_request(params) != protocol::Era::Modern)
        return;
    for (const char* key : {"tools", "prompts", "resources"})
        if (capabilities.contains(key) && capabilities[key].is_object())
            capabilities[key]["listChanged"] = true;
    if (capabilities.contains("resources") && capabilities["resources"].is_object())
        capabilities["resources"]["subscribe"] = true;
}

static void advertise_completions(fastmcpp::Json& capabilities, const FastMCP& app)
{
    if (app.completion_handler())
        capabilities["completions"] = fastmcpp::Json::object();
}

/// The template a completion reference names: the template itself first (its
/// identifier is not always a URI it matches), then one a concrete URI matches.
static bool completion_target_exists(const FastMCP& app, const server::CompletionReference& ref)
{
    if (ref.kind == server::CompletionReference::Kind::Prompt)
    {
        for (const auto& prompt : app.list_prompt_components())
            if (prompt.name == ref.name)
                return true;
        return false;
    }
    const auto templates = app.list_all_templates();
    for (const auto& templ : templates)
        if (templ.uri_template == ref.uri)
            return true;
    for (const auto& templ : templates)
        if (templ.match(ref.uri))
            return true;
    return false;
}

/// Serve `completion/complete`.
static fastmcpp::Json serve_completion(const FastMCP& app, const fastmcpp::Json& id,
                                       const fastmcpp::Json& params)
{
    const auto& handler = app.completion_handler();
    if (!handler)
        return make_error_response(id, kJsonRpcMethodNotFound, "Method not found",
                                   "completion/complete");

    auto invalid = [&]
    { return make_error_response(id, kJsonRpcInvalidParams, "Invalid request parameters", ""); };
    auto str_field = [](const fastmcpp::Json& obj, const char* key) -> const fastmcpp::Json*
    {
        if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string())
            return nullptr;
        return &obj[key];
    };
    const fastmcpp::Json ref_json = params.value("ref", fastmcpp::Json());
    const fastmcpp::Json arg_json = params.value("argument", fastmcpp::Json());
    const auto* type = str_field(ref_json, "type");
    const auto* arg_name = str_field(arg_json, "name");
    const auto* arg_value = str_field(arg_json, "value");
    if (!type || !arg_name || !arg_value)
        return invalid();

    server::CompletionReference ref;
    if (*type == "ref/prompt")
    {
        const auto* name = str_field(ref_json, "name");
        if (!name)
            return invalid();
        ref.kind = server::CompletionReference::Kind::Prompt;
        ref.name = name->get<std::string>();
    }
    else if (*type == "ref/resource")
    {
        const auto* uri = str_field(ref_json, "uri");
        if (!uri)
            return invalid();
        ref.kind = server::CompletionReference::Kind::ResourceTemplate;
        ref.uri = uri->get<std::string>();
    }
    else
    {
        return invalid();
    }

    std::optional<fastmcpp::Json> context;
    if (params.contains("context") && !params["context"].is_null())
    {
        const auto& ctx = params["context"];
        if (!ctx.is_object())
            return invalid();
        if (ctx.contains("arguments") && !ctx["arguments"].is_null())
        {
            if (!ctx["arguments"].is_object())
                return invalid();
            for (const auto& [k, v] : ctx["arguments"].items())
                if (!v.is_string())
                    return invalid();
            context = ctx["arguments"];
        }
    }

    fastmcpp::Json completion = {{"values", fastmcpp::Json::array()}};
    // A reference the client could not list gets an empty completion, so
    // completion never discloses what listing hides.
    if (completion_target_exists(app, ref))
    {
        try
        {
            completion = server::completion_to_json(handler(
                ref, {arg_name->get<std::string>(), arg_value->get<std::string>()}, context));
        }
        catch (const fastmcpp::McpError& e)
        {
            return mcp_error_response(id, e);
        }
        catch (const std::exception&)
        {
            return make_error_response(id, kJsonRpcInternalError, "Internal server error");
        }
    }
    return fastmcpp::Json{
        {"jsonrpc", "2.0"}, {"id", id}, {"result", fastmcpp::Json{{"completion", completion}}}};
}

/// Serve `subscriptions/listen`: open a stream and hand it to the transport.
static fastmcpp::Json serve_listen(const FastMCP& app, const fastmcpp::Json& id,
                                   const fastmcpp::Json& params)
{
    auto handler = app.listen_handler();
    const bool modern = era_of_request(params) == protocol::Era::Modern;
    if (!handler || !modern || !server::listen_streams_available())
        return make_error_response(id, kJsonRpcMethodNotFound, "Method not found",
                                   "subscriptions/listen");
    if (id.is_null())
        return make_error_response(id, kInvalidRequest,
                                   "subscriptions/listen requires a request id");
    auto requested = validate_subscription_filter(params.value("notifications", fastmcpp::Json()));
    if (!requested)
        return make_error_response(id, kJsonRpcInvalidParams, "Invalid request parameters", "");
    server::expire_unclaimed_listen_streams();
    try
    {
        return server::park_listen_stream(id, handler->open(id, *requested, server_info_json(app)));
    }
    catch (const fastmcpp::McpError& e)
    {
        return mcp_error_response(id, e);
    }
}

/// Serve @p method if a registered extension binds it. Returns nullopt when no
/// extension serves it (or, on the handshake era, when the binding is for other
/// versions and a built-in handler may still answer it).
static std::optional<fastmcpp::Json> dispatch_extension_method(const FastMCP& app,
                                                               const fastmcpp::Json& id,
                                                               const std::string& method,
                                                               const fastmcpp::Json& params)
{
    const server::MethodBinding* binding = app.extension_method(method);
    if (binding == nullptr)
        return std::nullopt;

    server::ExtensionRequest request;
    request.method = method;
    request.params = params;
    request.modern = era_of_request(params) == protocol::Era::Modern;
    request.protocol_version = wire_version_of_request(params);
    if (!binding->admits(request.protocol_version))
    {
        // The handshake era keeps its built-in SEP-1686 task handlers.
        if (!request.modern && (method == "tasks/get" || method == "tasks/cancel" ||
                                method == "tasks/result" || method == "tasks/list"))
            return std::nullopt;
        const std::string version =
            request.protocol_version.empty() ? "None" : "'" + request.protocol_version + "'";
        return jsonrpc_error(id, kJsonRpcMethodNotFound,
                             "Method '" + method + "' is not available at protocol version " +
                                 version + ".");
    }

    if (params.contains("_meta") && params["_meta"].is_object() &&
        params["_meta"].contains(kNameHeaderMetaKey) &&
        params["_meta"][kNameHeaderMetaKey].is_string())
    {
        request.has_mcp_name_header = true;
        request.mcp_name_header =
            decode_header_value(params["_meta"][kNameHeaderMetaKey].get<std::string>());
    }
    request.id = id;
    request.headers = http_headers_of_request(params);
    // Server-private routing facts are not part of what the client sent.
    if (request.params.contains("_meta") && request.params["_meta"].is_object())
    {
        auto& meta = request.params["_meta"];
        meta.erase(kEraMetaKey);
        meta.erase(kNameHeaderMetaKey);
        meta.erase(kHttpHeadersMetaKey);
        meta.erase(kNegotiatedVersionMetaKey);
    }

    try
    {
        fastmcpp::Json result = binding->handler(request);
        if (result.is_null())
            result = fastmcpp::Json::object();
        return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
    }
    catch (const fastmcpp::McpError& e)
    {
        return mcp_error_response(id, e);
    }
    catch (const std::exception& e)
    {
        return jsonrpc_error(id, kJsonRpcInternalError, e.what());
    }
}

/// Run a `tools/call` through the registered extensions' interceptors (first
/// registered outermost) and then the tool body.
/// A failure raised by a tool body as the CallToolResult a client sees: an
/// isError text result, as fastmcp does on every era. fastmcpp::Error carries
/// its message (fastmcp's ToolError / FastMCPError); a timeout, a lookup
/// failure, a protocol error or any other exception is prefixed with the
/// tool name. An unknown tool reads "Unknown tool: '<name>'".
static fastmcpp::Json tool_error_result(const std::string& name, std::exception_ptr error)
{
    std::string text;
    try
    {
        std::rethrow_exception(error);
    }
    catch (const fastmcpp::NotFoundError& e)
    {
        const std::string what = e.what();
        text = what == "tool not found: " + name ? "Unknown tool: '" + name + "'"
                                                 : "Error calling tool '" + name + "': " + what;
    }
    catch (const fastmcpp::ValidationError& e)
    {
        text = e.what();
    }
    catch (const fastmcpp::ToolTimeoutError& e)
    {
        text = "Error calling tool '" + name + "': " + e.what();
    }
    catch (const fastmcpp::McpError& e)
    {
        text = "Error calling tool '" + name + "': " + e.what();
    }
    catch (const fastmcpp::Error& e)
    {
        text = e.what();
    }
    catch (const std::exception& e)
    {
        text = "Error calling tool '" + name + "': " + e.what();
    }
    catch (...)
    {
        text = "Error calling tool '" + name + "'";
    }
    return fastmcpp::Json{
        {"content", fastmcpp::Json::array({fastmcpp::Json{{"type", "text"}, {"text", text}}})},
        {"isError", true}};
}

static std::string tool_error_text(const fastmcpp::Json& result)
{
    if (result.contains("content") && result["content"].is_array() && !result["content"].empty())
        return result["content"][0].value("text", std::string("tool error"));
    return "tool error";
}

/// Run @p run_tool, rendering a failure of the tool itself as an isError
/// result. A guard's InputRequired passes through.
static fastmcpp::Json
run_tool_reporting_errors(const std::string& name, const fastmcpp::Json& args,
                          const std::function<fastmcpp::Json(const fastmcpp::Json&)>& run_tool)
{
    try
    {
        return run_tool(args);
    }
    catch (const InputRequired&)
    {
        throw;
    }
    catch (...)
    {
        return tool_error_result(name, std::current_exception());
    }
}

/// Run @p run_tool, raising its failure typed: an unknown tool (NotFoundError),
/// a ValidationError, a timeout or any other fastmcpp::Error unchanged; anything
/// else (an McpError from the body, a std::exception) as fastmcpp::Error
/// "Error calling tool '<name>': ...". Middleware then sees the typed failure.
static fastmcpp::Json
run_tool_raising_errors(const std::string& name, const fastmcpp::Json& args,
                        const std::function<fastmcpp::Json(const fastmcpp::Json&)>& run_tool)
{
    try
    {
        return run_tool(args);
    }
    catch (const InputRequired&)
    {
        throw;
    }
    catch (const fastmcpp::McpError& e)
    {
        throw fastmcpp::Error("Error calling tool '" + name + "': " + e.what());
    }
    catch (const fastmcpp::Error&)
    {
        throw;
    }
    catch (const std::exception& e)
    {
        throw fastmcpp::Error("Error calling tool '" + name + "': " + e.what());
    }
    catch (...)
    {
        throw fastmcpp::Error("Error calling tool '" + name + "'");
    }
}

/// How a tools/call reports a failure of the tool itself.
enum class ToolErrors
{
    Raise,  ///< throw it (extensions' own errors always propagate)
    Report, ///< render it as an isError result, below the extensions
    Defer,  ///< throw it, normalized, for middleware to see; isError is applied above the chain
};

/// Carries a tool failure out of the dispatch core, past its JSON-RPC error
/// translation, to the middleware chain. Not a std::exception for that reason.
struct ToolCallFailure
{
    std::exception_ptr error;
};

/// Run a tool call through the registered extensions. With ToolErrors::Report
/// the tool body's failures become isError results; with ToolErrors::Defer they
/// are thrown normalized for the middleware chain. The extensions still see
/// (and may raise) protocol errors, and receive the raw `run_tool` for work
/// they defer (background tasks keep their own error mapping).
static fastmcpp::Json
invoke_tool_intercepted(const FastMCP& app, const std::string& name, const fastmcpp::Json& args,
                        const fastmcpp::Json& params,
                        std::function<fastmcpp::Json(const fastmcpp::Json&)> run_tool,
                        ToolErrors errors = ToolErrors::Raise)
{
    auto run_body = [&name, &run_tool, errors](const fastmcpp::Json& call_args) -> fastmcpp::Json
    {
        if (errors == ToolErrors::Report)
            return run_tool_reporting_errors(name, call_args, run_tool);
        if (errors == ToolErrors::Defer)
            return run_tool_raising_errors(name, call_args, run_tool);
        return run_tool(call_args);
    };
    const auto& extensions = app.extensions();
    if (extensions.empty())
        return run_body(args);

    server::ToolCallRequest request;
    request.name = name;
    request.arguments = args;
    request.meta = params.contains("_meta") && params["_meta"].is_object()
                       ? params["_meta"]
                       : fastmcpp::Json::object();
    request.modern = era_of_request(params) == protocol::Era::Modern;
    request.protocol_version = wire_version_of_request(params);
    request.run_tool = run_tool;

    server::ToolCallContinuation chain = [&request, run_body]()
    { return run_body(request.arguments); };
    for (auto it = extensions.rbegin(); it != extensions.rend(); ++it)
    {
        server::ServerExtension* extension = it->get();
        server::ToolCallContinuation outer = [extension, &request, next = std::move(chain)]()
        { return extension->intercept_tool_call(request, next); };
        chain = std::move(outer);
    }
    return chain();
}

static fastmcpp::Json jsonrpc_error(const fastmcpp::Json& id, int code, const std::string& message)
{
    return fastmcpp::Json{{"jsonrpc", "2.0"},
                          {"id", id.is_null() ? fastmcpp::Json() : id},
                          {"error", fastmcpp::Json{{"code", code}, {"message", message}}}};
}

static fastmcpp::Json resource_not_found(const fastmcpp::Json& id, const std::string& uri)
{
    return fastmcpp::Json{{"jsonrpc", "2.0"},
                          {"id", id.is_null() ? fastmcpp::Json() : id},
                          {"error", fastmcpp::Json{{"code", kMcpResourceNotFound},
                                                   {"message", "Resource not found: '" + uri + "'"},
                                                   {"data", fastmcpp::Json{{"uri", uri}}}}}};
}

static fastmcpp::Json prompt_not_found(const fastmcpp::Json& id, const std::string& name,
                                       const NotFoundError& e)
{
    const std::string what = e.what();
    const bool plain = what == "prompt not found: " + name || what == "Prompt not found: " + name;
    return jsonrpc_error(id, kJsonRpcInvalidParams,
                         plain ? "Unknown prompt: '" + name + "'" : what);
}

static fastmcpp::Json jsonrpc_tool_error(const fastmcpp::Json& id, const std::exception& e)
{
    if (const auto* mcp_error = dynamic_cast<const fastmcpp::McpError*>(&e))
        return mcp_error_response(id, *mcp_error);
    if (dynamic_cast<const fastmcpp::ToolTimeoutError*>(&e))
        return jsonrpc_error(id, kMcpToolTimeout, e.what());
    if (dynamic_cast<const fastmcpp::NotFoundError*>(&e))
        return jsonrpc_error(id, kJsonRpcInvalidParams, e.what());
    // Opt-in argument validation surfaces ValidationError; map it to JSON-RPC
    // -32602 (invalid params).
    if (dynamic_cast<const fastmcpp::ValidationError*>(&e))
        return jsonrpc_error(id, kJsonRpcInvalidParams, e.what());
    return jsonrpc_error(id, kJsonRpcInternalError, e.what());
}

/// A tool failure as an isError result, for handlers whose ToolManager reports tool errors.
/// A protocol error the tool raised stays a JSON-RPC error.
static fastmcpp::Json tool_error_response(const fastmcpp::Json& id, const std::string& name,
                                          const std::exception& e, std::exception_ptr error)
{
    if (const auto* mcp_error = dynamic_cast<const fastmcpp::McpError*>(&e))
        return mcp_error_response(id, *mcp_error);
    return fastmcpp::Json{
        {"jsonrpc", "2.0"}, {"id", id}, {"result", tool_error_result(name, error)}};
}

static void apply_read_cache_hint(fastmcpp::Json& result, const resources::ResourceContent& content)
{
    // A per-read hint wins over the server-wide one (DualEraHandler keeps
    // fields a handler set).
    if (content.ttl_ms)
        result["ttlMs"] = *content.ttl_ms;
    if (content.cache_scope)
        result["cacheScope"] = *content.cache_scope;
}

/// Apply pagination to a JSON array, returning a result object with the key and optional nextCursor
static fastmcpp::Json apply_pagination(const fastmcpp::Json& items, const std::string& key,
                                       const fastmcpp::Json& params, int page_size)
{
    fastmcpp::Json result_obj = {{key, items}};
    // A cursor is validated even when pagination is off.
    if (params.contains("cursor") && params["cursor"].is_string() &&
        !params["cursor"].get<std::string>().empty() &&
        !util::pagination::parse_cursor(params["cursor"].get<std::string>()))
        throw fastmcpp::McpError(kJsonRpcInvalidParams,
                                 "Invalid cursor: " + params["cursor"].get<std::string>());
    if (page_size <= 0)
        return result_obj;

    std::string cursor_str = params.value("cursor", std::string{});
    auto cursor = cursor_str.empty() ? std::nullopt : std::optional<std::string>{cursor_str};
    std::vector<fastmcpp::Json> vec(items.begin(), items.end());
    auto paginated = util::pagination::paginate_sequence(vec, cursor, page_size);

    result_obj[key] = paginated.items;
    if (paginated.next_cursor.has_value())
        result_obj["nextCursor"] = *paginated.next_cursor;
    return result_obj;
}

static bool schema_is_object(const fastmcpp::Json& schema)
{
    if (!schema.is_object())
        return false;

    auto it = schema.find("type");
    if (it != schema.end() && it->is_string() && it->get<std::string>() == "object")
        return true;

    if (schema.contains("properties"))
        return true;

    // Self-referencing types often use a top-level $ref into $defs.
    if (schema.contains("$ref") && schema.contains("$defs"))
        return true;

    return false;
}

// Extract session_id from request meta (injected by transports like SSE).
static std::string extract_session_id(const fastmcpp::Json& params)
{
    if (params.contains("_meta") && params["_meta"].is_object() &&
        params["_meta"].contains("session_id") && params["_meta"]["session_id"].is_string())
        return params["_meta"]["session_id"].get<std::string>();
    return "";
}

// Version to answer an initialize with, given what the client asked for.
//
// Every handler below used to advertise kDefaultVersion unconditionally, which
// meant a client's requested version was read by nobody and a session never
// actually negotiated anything. A client that only speaks an older revision now
// keeps working when kDefaultVersion moves.
static std::string negotiated_version(const fastmcpp::Json& params)
{
    return fastmcpp::protocol::negotiate(
        params.value("protocolVersion", std::string(fastmcpp::protocol::kDefaultVersion)));
}

static std::optional<fastmcpp::Json> extract_request_meta(const fastmcpp::Json& params)
{
    if (params.contains("_meta") && params["_meta"].is_object())
        return params["_meta"];
    return std::nullopt;
}

// Whether a tool's result is wrapped under {"result": ...}: its output schema carries the wrap
// marker, or is not an object schema and gets wrapped when advertised.
static bool schema_has_wrap_result(const fastmcpp::Json& schema)
{
    if (schema.is_null() || (schema.is_object() && schema.empty()))
        return false;
    if (schema.is_object() && schema.contains("x-fastmcp-wrap-result"))
        return schema["x-fastmcp-wrap-result"].is_boolean() &&
               schema["x-fastmcp-wrap-result"].get<bool>();
    return !schema_is_object(schema);
}

static fastmcpp::Json normalize_output_schema_for_mcp(const fastmcpp::Json& schema)
{
    if (schema.is_null() || (schema.is_object() && schema.empty()))
        return fastmcpp::Json();

    // Output schemas must be object-shaped (MCP structuredContent is an object).
    // For scalar/array outputs, wrap into {"result": ...} and annotate for clients.
    if (schema_is_object(schema))
        return schema;

    return fastmcpp::Json{
        {"type", "object"},
        {"properties", fastmcpp::Json{{"result", schema}}},
        {"required", fastmcpp::Json::array({"result"})},
        {"x-fastmcp-wrap-result", true},
    };
}

// A FastMCP tool as tools/list sends it. The title falls back to the
// annotations' title and then to one derived from the listed name.
static fastmcpp::Json fastmcp_tool_entry(const client::ToolInfo& tool_info)
{
    fastmcpp::Json tool_json = {{"name", tool_info.name}, {"inputSchema", tool_info.inputSchema}};
    std::optional<std::string> title;
    if (tool_info.title && !tool_info.title->empty())
        title = *tool_info.title;
    else if (tool_info.annotations && tool_info.annotations->is_object())
        if (auto it = tool_info.annotations->find("title"); it != tool_info.annotations->end() &&
                                                            it->is_string() &&
                                                            !it->get<std::string>().empty())
            title = it->get<std::string>();
    tool_json["title"] = title ? *title : internal::pystr::default_tool_title(tool_info.name);
    if (tool_info.description)
        tool_json["description"] = *tool_info.description;
    if (tool_info.outputSchema)
        if (auto out = normalize_output_schema_for_mcp(*tool_info.outputSchema); !out.is_null())
            tool_json["outputSchema"] = std::move(out);
    if (tool_info.execution)
        tool_json["execution"] = *tool_info.execution;
    if (tool_info.annotations && tool_info.annotations->is_object() &&
        !tool_info.annotations->empty())
        tool_json["annotations"] = *tool_info.annotations;
    if (tool_info.icons && !tool_info.icons->empty())
    {
        fastmcpp::Json icons_json = fastmcpp::Json::array();
        for (const auto& icon : *tool_info.icons)
        {
            fastmcpp::Json icon_obj = {{"src", icon.src}};
            if (icon.mime_type)
                icon_obj["mimeType"] = *icon.mime_type;
            if (icon.sizes)
                icon_obj["sizes"] = *icon.sizes;
            icons_json.push_back(icon_obj);
        }
        tool_json["icons"] = icons_json;
    }
    attach_meta_ui(tool_json, tool_info.app, tool_info._meta);
    attach_fastmcp_meta(tool_json, tool_info.version, meta_tags(tool_info._meta));
    return tool_json;
}

static fastmcpp::Json make_tool_entry(
    const std::string& name, const std::string& description, const fastmcpp::Json& schema,
    const std::optional<std::string>& title = std::nullopt,
    const std::optional<std::vector<fastmcpp::Icon>>& icons = std::nullopt,
    const fastmcpp::Json& output_schema = fastmcpp::Json(),
    fastmcpp::TaskSupport task_support = fastmcpp::TaskSupport::Forbidden, bool sequential = false,
    const std::optional<fastmcpp::AppConfig>& app = std::nullopt,
    const std::optional<fastmcpp::Json>& meta = std::nullopt,
    const std::optional<std::string>& version = std::nullopt,
    const std::optional<fastmcpp::Json>& annotations = std::nullopt,
    const std::vector<std::string>& tags = {})
{
    fastmcpp::Json entry = {
        {"name", name},
    };
    if (title)
        entry["title"] = *title;
    if (!description.empty())
        entry["description"] = description;
    // Schema may be empty
    if (!schema.is_null() && !schema.empty())
        entry["inputSchema"] = schema;
    else
        entry["inputSchema"] = fastmcpp::Json::object();
    if (!output_schema.is_null() && !output_schema.empty())
        entry["outputSchema"] = normalize_output_schema_for_mcp(output_schema);
    if (task_support != fastmcpp::TaskSupport::Forbidden || sequential)
    {
        fastmcpp::Json execution = fastmcpp::Json::object();
        if (task_support != fastmcpp::TaskSupport::Forbidden)
            execution["taskSupport"] = fastmcpp::to_string(task_support);
        if (sequential)
            execution["concurrency"] = "sequential";
        entry["execution"] = execution;
    }
    // Add icons if present
    if (icons && !icons->empty())
    {
        fastmcpp::Json icons_json = fastmcpp::Json::array();
        for (const auto& icon : *icons)
        {
            fastmcpp::Json icon_obj = {{"src", icon.src}};
            if (icon.mime_type)
                icon_obj["mimeType"] = *icon.mime_type;
            if (icon.sizes)
                icon_obj["sizes"] = *icon.sizes;
            icons_json.push_back(icon_obj);
        }
        entry["icons"] = icons_json;
    }
    if (annotations && !annotations->is_null() && !annotations->empty())
        entry["annotations"] = *annotations;
    attach_meta_ui(entry, app, meta);
    attach_fastmcp_meta(entry, version, tags);
    return entry;
}

// ---------------------------------------------------------------------------
// Simple in-process task registry (SEP-1686 subset)
// ---------------------------------------------------------------------------

namespace
{
struct TaskInfo
{
    std::string task_id;
    std::string task_type;            // e.g., "tool"
    std::string component_identifier; // tool name, prompt name, or resource URI
    std::string status;               // "queued", "running", "completed", "failed", "cancelled"
    std::string status_message;
    std::string created_at;      // ISO8601 string (best-effort)
    std::string last_updated_at; // ISO8601 string (best-effort)
    int ttl_ms{60000};
};

inline std::string mcp_status_from_internal(const std::string& status)
{
    // Per SEP-1686 final spec: tasks MUST begin in "working".
    // fastmcpp tracks "queued"/"running" internally; map both to "working" externally.
    if (status == "queued" || status == "running")
        return "working";
    return status;
}

inline std::string to_iso8601_now()
{
    using clock = std::chrono::system_clock;
    auto now = clock::now();
    std::time_t t = clock::to_time_t(now);
#ifdef _WIN32
    std::tm tm;
    gmtime_s(&tm, &t);
#else
    std::tm tm;
    gmtime_r(&t, &tm);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    return oss.str();
}

class TaskRegistry
{
  public:
    explicit TaskRegistry(SessionAccessor session_accessor = {})
        : session_accessor_(std::move(session_accessor))
    {
        worker_ = std::thread([this]() { worker_loop(); });
    }

    ~TaskRegistry()
    {
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            stop_requested_ = true;
        }
        queue_cv_.notify_all();
        if (worker_.joinable())
            worker_.join();
    }

    struct CreateResult
    {
        std::string task_id;
        std::string created_at;
    };

    CreateResult create_task(const std::string& task_type, const std::string& component_identifier,
                             int ttl_ms, std::string owner_session_id)
    {
        TaskEntry entry;
        entry.info.task_id = generate_task_id();
        entry.info.task_type = task_type;
        entry.info.component_identifier = component_identifier;
        entry.info.status = "queued";
        entry.info.status_message = "";
        entry.info.ttl_ms = ttl_ms;
        entry.info.created_at = to_iso8601_now();
        entry.info.last_updated_at = entry.info.created_at;
        entry.created_tp = std::chrono::steady_clock::now();
        entry.last_updated_tp = entry.created_tp;
        entry.owner_session_id = std::move(owner_session_id);
        entry.principal = server::current_principal();
        entry.cancel_requested = std::make_shared<std::atomic_bool>(false);

        std::string task_id = entry.info.task_id;
        std::string created_at = entry.info.created_at;
        auto notify = build_status_notification(entry, /*include_non_terminal=*/true);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_[entry.info.task_id] = std::move(entry);
        }

        if (notify)
            send_status_notification(*notify);

        return {std::move(task_id), std::move(created_at)};
    }

    void enqueue_task(const std::string& task_id, std::function<fastmcpp::Json()> work)
    {
        // The worker serves the task under the submitting request's principal.
        work = [token = server::current_access_token_handle(), inner = std::move(work),
                request = server::current_request_scope()]
        {
            server::AccessTokenScope scope(token);
            server::RequestScopeGuard context(request);
            return inner();
        };
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = tasks_.find(task_id);
            if (it == tasks_.end())
                return;
            it->second.work = std::move(work);
        }

        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            queue_.push_back(task_id);
        }
        queue_cv_.notify_one();
    }

    std::optional<TaskInfo> get_task(const std::string& task_id)
    {
        purge_expired_locked();

        std::lock_guard<std::mutex> lock(mutex_);
        auto it = tasks_.find(task_id);
        if (it == tasks_.end() || it->second.principal != server::current_principal())
            return std::nullopt;
        return it->second.info;
    }

    std::vector<TaskInfo> list_tasks()
    {
        purge_expired_locked();

        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<TaskInfo> result;
        result.reserve(tasks_.size());
        for (const auto& kv : tasks_)
            if (kv.second.principal == server::current_principal())
                result.push_back(kv.second.info);
        return result;
    }

    enum class ResultState
    {
        NotFound,
        NotReady,
        Completed,
        Failed,
        Cancelled,
    };

    struct ResultQuery
    {
        ResultState state{ResultState::NotFound};
        fastmcpp::Json payload;
        std::string error_message;
    };

    ResultQuery get_result(const std::string& task_id)
    {
        purge_expired_locked();

        std::lock_guard<std::mutex> lock(mutex_);
        auto it = tasks_.find(task_id);
        if (it == tasks_.end() || it->second.principal != server::current_principal())
        {
            ResultQuery query;
            query.state = ResultState::NotFound;
            return query;
        }

        const auto& info = it->second.info;
        if (info.status == "completed")
        {
            ResultQuery query;
            query.state = ResultState::Completed;
            query.payload = it->second.result_payload;
            return query;
        }
        if (info.status == "failed")
        {
            ResultQuery query;
            query.state = ResultState::Failed;
            query.error_message = it->second.error_message;
            return query;
        }
        if (info.status == "cancelled")
        {
            ResultQuery query;
            query.state = ResultState::Cancelled;
            query.error_message = it->second.error_message;
            return query;
        }

        ResultQuery query;
        query.state = ResultState::NotReady;
        return query;
    }

    bool cancel(const std::string& task_id)
    {
        purge_expired_locked();

        std::optional<StatusNotification> notify;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = tasks_.find(task_id);
            if (it == tasks_.end() || it->second.principal != server::current_principal())
                return false;

            auto& entry = it->second;
            if (entry.cancel_requested)
                entry.cancel_requested->store(true);

            if (entry.info.status == "queued" || entry.info.status == "running")
            {
                entry.info.status = "cancelled";
                entry.info.status_message = "Task cancelled";
                entry.error_message = "Task cancelled";
                entry.info.last_updated_at = to_iso8601_now();
                entry.last_updated_tp = std::chrono::steady_clock::now();
                notify = build_status_notification(entry, /*include_non_terminal=*/false);
            }
        }

        if (notify)
            send_status_notification(*notify);
        return true;
    }

  private:
    bool set_status_message(const std::string& task_id, std::string message)
    {
        std::optional<StatusNotification> notify;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = tasks_.find(task_id);
            if (it == tasks_.end())
                return false;

            auto& entry = it->second;
            bool terminal = (entry.info.status == "completed" || entry.info.status == "failed" ||
                             entry.info.status == "cancelled");
            if (terminal)
                return false;

            if (entry.info.status_message == message)
                return true;

            entry.info.status_message = std::move(message);
            entry.info.last_updated_at = to_iso8601_now();
            entry.last_updated_tp = std::chrono::steady_clock::now();
            notify = build_status_notification(entry, /*include_non_terminal=*/true);
        }

        if (notify)
            send_status_notification(*notify);
        return true;
    }

    static void tls_set_status_message(void* ctx, const std::string& task_id,
                                       const std::string& message)
    {
        auto* self = static_cast<TaskRegistry*>(ctx);
        (void)self->set_status_message(task_id, message);
    }

    struct TaskEntry
    {
        TaskInfo info;
        std::optional<std::string> principal;
        std::chrono::steady_clock::time_point created_tp{};
        std::chrono::steady_clock::time_point last_updated_tp{};
        std::string owner_session_id;
        std::shared_ptr<std::atomic_bool> cancel_requested;
        std::function<fastmcpp::Json()> work;
        fastmcpp::Json result_payload;
        std::string error_message;
    };

    struct StatusNotification
    {
        std::string owner_session_id;
        fastmcpp::Json params;
    };

    std::optional<StatusNotification> build_status_notification(const TaskEntry& entry,
                                                                bool include_non_terminal) const
    {
        if (entry.owner_session_id.empty())
            return std::nullopt;

        const auto& info = entry.info;
        bool terminal =
            (info.status == "completed" || info.status == "failed" || info.status == "cancelled");
        if (!terminal && !include_non_terminal)
            return std::nullopt;

        fastmcpp::Json status_params = {
            {"taskId", info.task_id},       {"status", mcp_status_from_internal(info.status)},
            {"createdAt", info.created_at}, {"lastUpdatedAt", info.last_updated_at},
            {"ttl", info.ttl_ms},           {"pollInterval", 1000},
        };
        if (!info.status_message.empty())
            status_params["statusMessage"] = info.status_message;

        return StatusNotification{entry.owner_session_id, std::move(status_params)};
    }

    void send_status_notification(const StatusNotification& notification) const
    {
        if (!session_accessor_)
            return;
        auto session = session_accessor_(notification.owner_session_id);
        if (!session)
            return;

        session->send_notification("notifications/tasks/status", notification.params);
    }

    void worker_loop()
    {
        while (true)
        {
            std::string task_id;
            {
                std::unique_lock<std::mutex> lock(queue_mutex_);
                queue_cv_.wait(lock, [&] { return stop_requested_ || !queue_.empty(); });
                if (stop_requested_ && queue_.empty())
                    break;
                task_id = std::move(queue_.front());
                queue_.pop_front();
            }

            execute_task(task_id);
        }
    }

    void execute_task(const std::string& task_id)
    {
        std::function<fastmcpp::Json()> work;
        std::shared_ptr<std::atomic_bool> cancel_requested;
        std::optional<StatusNotification> notify;
        bool should_execute = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = tasks_.find(task_id);
            if (it == tasks_.end())
                return;

            auto& entry = it->second;
            cancel_requested = entry.cancel_requested;
            if (cancel_requested && cancel_requested->load() && entry.info.status == "queued")
            {
                entry.info.status = "cancelled";
                entry.info.status_message = "Task cancelled";
                entry.error_message = "Task cancelled";
                entry.info.last_updated_at = to_iso8601_now();
                entry.last_updated_tp = std::chrono::steady_clock::now();
                notify = build_status_notification(entry, /*include_non_terminal=*/false);
            }
            else if (entry.info.status == "queued")
            {
                entry.info.status = "running";
                entry.info.last_updated_at = to_iso8601_now();
                entry.last_updated_tp = std::chrono::steady_clock::now();
                work = entry.work;
                should_execute = true;
                notify = build_status_notification(entry, /*include_non_terminal=*/true);
            }
            // else: already terminal or running - nothing to do
        }

        if (notify)
        {
            send_status_notification(*notify);
            if (!should_execute)
                return;
        }
        if (!should_execute)
            return;

        if (!work)
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = tasks_.find(task_id);
                if (it == tasks_.end())
                    return;
                auto& entry = it->second;
                entry.info.status = "failed";
                entry.info.status_message = "Task has no work scheduled";
                entry.error_message = "Task has no work scheduled";
                entry.info.last_updated_at = to_iso8601_now();
                entry.last_updated_tp = std::chrono::steady_clock::now();
                notify = build_status_notification(entry, /*include_non_terminal=*/false);
            }
            if (notify)
                send_status_notification(*notify);
            return;
        }

        bool ok = false;
        fastmcpp::Json payload;
        std::string error;
        try
        {
            struct TaskTlsScope
            {
                explicit TaskTlsScope(TaskRegistry* registry, const std::string& task_id)
                {
                    fastmcpp::mcp::tasks::detail::set_current_task(
                        registry, &TaskRegistry::tls_set_status_message, task_id);
                }
                ~TaskTlsScope()
                {
                    fastmcpp::mcp::tasks::detail::clear_current_task();
                }
            };

            TaskTlsScope scope(this, task_id);
            payload = work();
            ok = true;
        }
        catch (const std::exception& e)
        {
            ok = false;
            error = e.what();
        }
        catch (...)
        {
            ok = false;
            error = "Unknown task error";
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = tasks_.find(task_id);
            if (it == tasks_.end())
                return;
            auto& entry = it->second;

            if (entry.cancel_requested && entry.cancel_requested->load())
            {
                entry.info.status = "cancelled";
                entry.info.status_message = "Task cancelled";
                entry.error_message = "Task cancelled";
                entry.info.last_updated_at = to_iso8601_now();
                entry.last_updated_tp = std::chrono::steady_clock::now();
            }
            else if (ok)
            {
                entry.result_payload = std::move(payload);
                entry.info.status = "completed";
                entry.info.status_message = "Task completed successfully";
            }
            else
            {
                entry.info.status = "failed";
                entry.info.status_message = "Task failed";
                entry.error_message = error.empty() ? "Task failed" : error;
            }

            entry.info.last_updated_at = to_iso8601_now();
            entry.last_updated_tp = std::chrono::steady_clock::now();

            notify = build_status_notification(entry, /*include_non_terminal=*/false);
        }

        if (notify)
            send_status_notification(*notify);
    }

    void purge_expired_locked()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        purge_expired_locked_no_lock();
    }

    void purge_expired_locked_no_lock()
    {
        auto now = std::chrono::steady_clock::now();
        for (auto it = tasks_.begin(); it != tasks_.end();)
        {
            const auto& entry = it->second;
            const auto& info = entry.info;
            bool terminal = (info.status == "completed" || info.status == "failed" ||
                             info.status == "cancelled");
            if (!terminal)
            {
                ++it;
                continue;
            }

            auto age_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - entry.last_updated_tp)
                    .count();
            if (age_ms > info.ttl_ms)
                it = tasks_.erase(it);
            else
                ++it;
        }
    }

    std::string generate_task_id()
    {
        uint64_t id = next_id_.fetch_add(1, std::memory_order_relaxed) + 1;
        return "task-" + std::to_string(id);
    }

    std::mutex mutex_;
    std::unordered_map<std::string, TaskEntry> tasks_;
    std::atomic<uint64_t> next_id_{0};

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<std::string> queue_;
    bool stop_requested_{false};
    std::thread worker_;

    SessionAccessor session_accessor_;
};

// Helper: convert a tool invocation JSON result into an MCP CallToolResult payload.
// For tools that declare an outputSchema, include structuredContent.
// When wrap_result is true, adds _meta: {"fastmcp": {"wrap_result": true}}.
/// JSON cannot carry NaN or Infinity (nlohmann would write `null`): a tool
/// result holding one fails as a tool error naming where.
void reject_nonfinite(const fastmcpp::Json& value, const std::string& path = "$")
{
    if (value.is_number_float())
    {
        const double d = value.get<double>();
        if (!std::isfinite(d))
            throw fastmcpp::Error("Tool result contains a non-finite float (" +
                                  std::string(std::isnan(d) ? "nan"
                                              : d > 0       ? "inf"
                                                            : "-inf") +
                                  ") at " + path + "; JSON cannot represent NaN or Infinity");
    }
    else if (value.is_object())
    {
        for (const auto& [key, item] : value.items())
            reject_nonfinite(item, path + "." + key);
    }
    else if (value.is_array())
    {
        for (size_t i = 0; i < value.size(); ++i)
            reject_nonfinite(value[i], path + "[" + std::to_string(i) + "]");
    }
}

fastmcpp::Json build_fastmcp_tool_result(const fastmcpp::Json& result,
                                         bool include_structured_content = false,
                                         bool wrap_result = false)
{
    // A guard tool asking for input (SEP-2322): the result is the ask, not tool output.
    if (is_input_required(result))
        return result;
    reject_nonfinite(result);

    // If the tool already returned a CallToolResult-like object, preserve it (including isError,
    // structuredContent, and _meta).
    if (result.is_object() && result.contains("content"))
    {
        fastmcpp::Json payload = result;
        if (!payload["content"].is_array())
        {
            if (payload["content"].is_object())
                payload["content"] = fastmcpp::Json::array({payload["content"]});
            else
                payload["content"] = fastmcpp::Json::array();
        }
        if (payload.contains("structuredContent") && !payload["structuredContent"].is_object())
            payload["structuredContent"] =
                fastmcpp::Json{{"result", std::move(payload["structuredContent"])}};
        if (!payload.contains("isError"))
            payload["isError"] = false;
        // Merge wrap_result into existing _meta
        if (wrap_result)
        {
            fastmcpp::Json meta = payload.contains("_meta") && payload["_meta"].is_object()
                                      ? payload["_meta"]
                                      : fastmcpp::Json::object();
            meta["fastmcp"] = fastmcpp::Json{{"wrap_result", true}};
            payload["_meta"] = std::move(meta);
        }
        return payload;
    }

    fastmcpp::Json content = fastmcpp::Json::array();
    if (result.is_array())
        content = result;
    else if (result.is_string())
        content = fastmcpp::Json::array(
            {fastmcpp::Json{{"type", "text"}, {"text", result.get<std::string>()}}});
    else
        content =
            fastmcpp::Json::array({fastmcpp::Json{{"type", "text"}, {"text", result.dump()}}});

    fastmcpp::Json payload = fastmcpp::Json{{"content", content}, {"isError", false}};
    if (include_structured_content)
    {
        if (result.is_object())
            payload["structuredContent"] = result;
        else
            payload["structuredContent"] = fastmcpp::Json{{"result", result}};
    }
    else if (result.is_object())
    {
        // Without an output schema an object result is still structured content.
        payload["structuredContent"] = result;
    }
    if (wrap_result)
        payload["_meta"] = fastmcpp::Json{{"fastmcp", fastmcpp::Json{{"wrap_result", true}}}};
    return payload;
}

// Extract SEP-1686 task TTL from request params._meta if present.
inline bool extract_task_ttl(const fastmcpp::Json& params, int& ttl_ms_out)
{
    ttl_ms_out = 60000;
    if (!params.contains("_meta") || !params["_meta"].is_object())
        return false;
    const auto& meta = params["_meta"];
    auto it = meta.find("modelcontextprotocol.io/task");
    if (it == meta.end() || !it->is_object())
        return false;
    const auto& task_meta = *it;
    if (task_meta.contains("ttl") && task_meta["ttl"].is_number_integer())
        ttl_ms_out = task_meta["ttl"].get<int>();
    return true;
}

inline fastmcpp::Json tasks_capabilities()
{
    return fastmcpp::Json{
        {"list", fastmcpp::Json::object()},
        {"cancel", fastmcpp::Json::object()},
        {"requests",
         fastmcpp::Json{
             {"tools", fastmcpp::Json{{"call", fastmcpp::Json::object()}}},
             {"prompts", fastmcpp::Json{{"get", fastmcpp::Json::object()}}},
             {"resources", fastmcpp::Json{{"read", fastmcpp::Json::object()}}},
         }},
    };
}

inline bool app_supports_tasks(const fastmcpp::FastMCP& app)
{
    for (const auto& [name, tool] : app.list_all_tools())
        if (tool && tool->task_support() != fastmcpp::TaskSupport::Forbidden)
            return true;
    for (const auto& res : app.list_all_resources(std::nullopt, true))
        if (res.task_support != fastmcpp::TaskSupport::Forbidden)
            return true;
    for (const auto& templ : app.list_all_templates(std::nullopt, true))
        if (templ.task_support != fastmcpp::TaskSupport::Forbidden)
            return true;
    for (const auto& prompt : app.list_prompt_components(std::nullopt, true))
        if (prompt.task_support != fastmcpp::TaskSupport::Forbidden)
            return true;
    return false;
}

inline std::optional<fastmcpp::TaskSupport> find_tool_task_support(const fastmcpp::FastMCP& app,
                                                                   const std::string& name)
{
    for (const auto& [tool_name, tool] : app.list_all_tools())
        if (tool_name == name && tool)
            return tool->task_support();
    return std::nullopt;
}

inline std::optional<fastmcpp::TaskSupport> find_prompt_task_support(const fastmcpp::FastMCP& app,
                                                                     const std::string& name,
                                                                     const util::versions::Pin& pin)
{
    for (const auto& prompt : app.list_prompt_components(pin))
        if (prompt.name == name)
            return prompt.task_support;
    return std::nullopt;
}

inline std::optional<fastmcpp::TaskSupport>
find_resource_task_support(const fastmcpp::FastMCP& app, const std::string& uri,
                           const util::versions::Pin& pin)
{
    for (const auto& res : app.list_all_resources(pin))
        if (res.uri == uri)
            return res.task_support;
    std::optional<fastmcpp::TaskSupport> support;
    util::versions::Pin best;
    for (const auto& templ : app.list_all_templates(pin))
        if (templ.match(uri) && (!support || util::versions::newer(templ.version, best)))
        {
            support = templ.task_support;
            best = templ.version;
        }
    return support;
}
} // namespace

bool output_schema_wraps_result(const fastmcpp::Json& output_schema)
{
    return schema_has_wrap_result(output_schema);
}

fastmcpp::Json tool_call_result(const fastmcpp::Json& tool_output, bool include_structured_content,
                                bool wrap_result)
{
    return build_fastmcp_tool_result(tool_output, include_structured_content, wrap_result);
}

std::function<fastmcpp::Json(const fastmcpp::Json&)>
make_mcp_handler(const std::string& server_name, const std::string& version,
                 const tools::ToolManager& tools,
                 const std::unordered_map<std::string, std::string>& descriptions,
                 const std::unordered_map<std::string, fastmcpp::Json>& input_schemas_override,
                 const std::optional<std::string>& instructions)
{
    return [server_name, version, &tools, descriptions, input_schemas_override,
            instructions](const fastmcpp::Json& message) -> fastmcpp::Json
    {
        if (auto invalid = invalid_request_response(message))
            return *invalid;
        try
        {
            const auto id = message.contains("id") ? message.at("id") : fastmcpp::Json();
            std::string method = message.value("method", "");
            fastmcpp::Json params = message.value("params", fastmcpp::Json::object());
            const std::string session_id = extract_session_id(params);

            if (method == "initialize")
            {
                fastmcpp::Json result_obj = {
                    {"protocolVersion", negotiated_version(params)},
                    {"capabilities", fastmcpp::Json{{"tools", fastmcpp::Json::object()}}},
                    {"serverInfo", fastmcpp::Json{{"name", server_name}, {"version", version}}},
                };
                if (instructions.has_value())
                    result_obj["instructions"] = *instructions;
                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result_obj}};
            }

            if (method == "ping")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"}, {"id", id}, {"result", fastmcpp::Json::object()}};
            }

            if (method == "tools/list")
            {
                fastmcpp::Json tools_array = fastmcpp::Json::array();
                for (auto& name : tools.list_names())
                {
                    // Get full tool object to access all fields
                    const auto& tool = tools.get(name);

                    fastmcpp::Json schema = fastmcpp::Json::object();
                    auto it = input_schemas_override.find(name);
                    if (it != input_schemas_override.end())
                    {
                        schema = it->second;
                    }
                    else
                    {
                        try
                        {
                            schema = tool.input_schema();
                        }
                        catch (...)
                        {
                            schema = fastmcpp::Json::object();
                        }
                    }

                    // Get description from override map or from tool
                    std::string desc = "";
                    auto dit = descriptions.find(name);
                    if (dit != descriptions.end())
                        desc = dit->second;
                    else if (tool.description())
                        desc = *tool.description();

                    tools_array.push_back(make_tool_entry(
                        name, desc, schema, tool.title(), tool.icons(), tool.output_schema(),
                        tool.task_support(), tool.sequential(), tool.app(), tool.meta(),
                        tool.version(), tool.annotations(), tool.tags()));
                }

                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", fastmcpp::Json{{"tools", tools_array}}}};
            }

            if (method == "tools/call")
            {
                std::string name = params.value("name", "");
                fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                if (name.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing tool name");
                auto span = telemetry::server_span(
                    "tool " + name, "tools/call", server_name, "tool", name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    const auto& tool = tools.get(name, tool_version_pin(params));
                    bool has_output_schema =
                        !normalize_output_schema_for_mcp(tool.output_schema()).is_null();
                    bool wrap_result = schema_has_wrap_result(tool.output_schema());

                    auto result = tool.invoke(args);
                    fastmcpp::Json result_payload =
                        build_fastmcp_tool_result(result, has_output_schema, wrap_result);
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", result_payload}};
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    if (tools.report_tool_errors())
                        return tool_error_response(id, name, e, std::current_exception());
                    return jsonrpc_tool_error(id, e);
                }
            }

            if (method == "resources/list")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", fastmcpp::Json{{"resources", fastmcpp::Json::array()}}}};
            }
            if (method == "resources/read")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", fastmcpp::Json{{"contents", fastmcpp::Json::array()}}}};
            }
            if (method == "prompts/list")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", fastmcpp::Json{{"prompts", fastmcpp::Json::array()}}}};
            }
            if (method == "prompts/get")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", fastmcpp::Json{{"messages", fastmcpp::Json::array()}}}};
            }

            // Fallback: allow custom routes (resources/prompts/etc.) registered on server-like
            // adapters
            try
            {
                auto routed = tools.invoke(method, params);
                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
            }
            catch (const InputRequired&)
            {
                throw;
            }
            catch (...)
            {
                // fall through to not found
            }

            return jsonrpc_error(message.value("id", fastmcpp::Json()), kJsonRpcMethodNotFound,
                                 std::string("Method '") + method + "' not found");
        }
        catch (const fastmcpp::McpError& e)
        {
            return mcp_error_response(message.value("id", fastmcpp::Json()), e);
        }
        catch (const std::exception& e)
        {
            return jsonrpc_error(message.value("id", fastmcpp::Json()), kJsonRpcInternalError,
                                 e.what());
        }
    };
}

std::function<fastmcpp::Json(const fastmcpp::Json&)> make_mcp_handler(
    const std::string& server_name, const std::string& version, const server::Server& server,
    const std::vector<std::tuple<std::string, std::string, fastmcpp::Json>>& tools_meta)
{
    return
        [server_name, version, &server, tools_meta](const fastmcpp::Json& message) -> fastmcpp::Json
    {
        if (auto invalid = invalid_request_response(message))
            return *invalid;
        try
        {
            const auto id = message.contains("id") ? message.at("id") : fastmcpp::Json();
            std::string method = message.value("method", "");
            fastmcpp::Json params = message.value("params", fastmcpp::Json::object());
            const std::string session_id = extract_session_id(params);

            if (method == "initialize")
            {
                // Build serverInfo from Server metadata (v2.13.0+)
                fastmcpp::Json serverInfo = {{"name", server.name()},
                                             {"version", server.version()}};
                if (server.description())
                    serverInfo["description"] = *server.description();

                // Add optional fields if present
                if (server.website_url())
                    serverInfo["websiteUrl"] = *server.website_url();
                if (server.icons())
                {
                    fastmcpp::Json icons_array = fastmcpp::Json::array();
                    for (const auto& icon : *server.icons())
                    {
                        fastmcpp::Json icon_json;
                        to_json(icon_json, icon);
                        icons_array.push_back(icon_json);
                    }
                    serverInfo["icons"] = icons_array;
                }

                fastmcpp::Json result_obj = {
                    {"protocolVersion", negotiated_version(params)},
                    {"capabilities", fastmcpp::Json{{"tools", fastmcpp::Json::object()}}},
                    {"serverInfo", serverInfo}};
                if (server.instructions().has_value())
                    result_obj["instructions"] = *server.instructions();
                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result_obj}};
            }

            if (method == "ping")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"}, {"id", id}, {"result", fastmcpp::Json::object()}};
            }

            if (method == "tools/list")
            {
                // Build base tools list from tools_meta
                fastmcpp::Json tools_array = fastmcpp::Json::array();
                for (const auto& t : tools_meta)
                {
                    const auto& name = std::get<0>(t);
                    const auto& desc = std::get<1>(t);
                    const auto& schema = std::get<2>(t);
                    tools_array.push_back(make_tool_entry(name, desc, schema));
                }

                // Create result object that can be modified by hooks
                fastmcpp::Json result = fastmcpp::Json{{"tools", tools_array}};

                // Try to route through server to trigger BeforeHooks and AfterHooks
                try
                {
                    auto hooked_result = server.handle("tools/list", params);
                    // If a route exists and returned a result, use it
                    if (hooked_result.contains("tools"))
                        result = hooked_result;
                }
                catch (...)
                {
                    // No route exists - that's fine, we'll use our base result
                    // But we still want AfterHooks to run, so we need to manually trigger them
                    // Since Server::handle() threw, hooks weren't applied.
                    // For now, just return base result - hooks won't augment it.
                }

                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
            }

            if (method == "tools/call")
            {
                std::string name = params.value("name", "");
                fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                if (name.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing tool name");
                auto span = telemetry::server_span(
                    "tool " + name, "tools/call", server.name(), "tool", name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    auto result = server.handle(name, args);
                    fastmcpp::Json result_payload = build_fastmcp_tool_result(result);
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", result_payload}};
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_tool_error(id, e);
                }
            }

            if (method == "resources/list")
            {
                try
                {
                    auto routed = server.handle(method, params);
                    return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
                }
                catch (...)
                {
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", fastmcpp::Json{{"resources", fastmcpp::Json::array()}}}};
                }
            }
            if (method == "resources/read")
            {
                std::string uri = params.value("uri", "");
                auto span = telemetry::server_span(
                    "resource " + uri, "resources/read", server.name(), "resource", uri,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    auto routed = server.handle(method, params);
                    return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
                }
                catch (const InputRequired&)
                {
                    throw;
                }
                catch (...)
                {
                    if (span.active())
                        span.span().record_exception("resource read failed");
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", fastmcpp::Json{{"contents", fastmcpp::Json::array()}}}};
                }
            }
            if (method == "prompts/list")
            {
                try
                {
                    auto routed = server.handle(method, params);
                    return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
                }
                catch (...)
                {
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", fastmcpp::Json{{"prompts", fastmcpp::Json::array()}}}};
                }
            }
            if (method == "prompts/get")
            {
                std::string prompt_name = params.value("name", "");
                auto span = telemetry::server_span(
                    "prompt " + prompt_name, "prompts/get", server.name(), "prompt", prompt_name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    auto routed = server.handle(method, params);
                    return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
                }
                catch (const InputRequired&)
                {
                    throw;
                }
                catch (...)
                {
                    if (span.active())
                        span.span().record_exception("prompt get failed");
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", fastmcpp::Json{{"messages", fastmcpp::Json::array()}}}};
                }
            }

            // Route any other method to the server (resources/prompts/etc.)
            try
            {
                auto routed = server.handle(method, params);
                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
            }
            catch (const std::exception& e)
            {
                return jsonrpc_error(id, kJsonRpcInternalError, e.what());
            }

            return jsonrpc_error(message.value("id", fastmcpp::Json()), kJsonRpcMethodNotFound,
                                 std::string("Method '") + method + "' not found");
        }
        catch (const fastmcpp::McpError& e)
        {
            return mcp_error_response(message.value("id", fastmcpp::Json()), e);
        }
        catch (const std::exception& e)
        {
            return jsonrpc_error(message.value("id", fastmcpp::Json()), kJsonRpcInternalError,
                                 e.what());
        }
    };
}

std::function<fastmcpp::Json(const fastmcpp::Json&)>
make_mcp_handler(const std::string& server_name, const std::string& version,
                 const server::Server& server, const tools::ToolManager& tools,
                 const std::unordered_map<std::string, std::string>& descriptions)
{
    // Build meta vector from ToolManager
    std::vector<std::tuple<std::string, std::string, fastmcpp::Json>> tools_meta;
    for (const auto& name : tools.list_names())
    {
        fastmcpp::Json schema = fastmcpp::Json::object();
        try
        {
            schema = tools.input_schema_for(name);
        }
        catch (...)
        {
            schema = fastmcpp::Json::object();
        }
        std::string desc;
        auto it = descriptions.find(name);
        if (it != descriptions.end())
            desc = it->second;
        tools_meta.emplace_back(name, desc, schema);
    }

    // Create handler that captures both server AND tools
    // This allows tools/call to use tools.invoke() directly
    return [server_name, version, &server, &tools,
            tools_meta](const fastmcpp::Json& message) -> fastmcpp::Json
    {
        if (auto invalid = invalid_request_response(message))
            return *invalid;
        try
        {
            const auto id = message.contains("id") ? message.at("id") : fastmcpp::Json();
            std::string method = message.value("method", "");
            fastmcpp::Json params = message.value("params", fastmcpp::Json::object());
            const std::string session_id = extract_session_id(params);

            if (method == "initialize")
            {
                fastmcpp::Json serverInfo = {{"name", server.name()},
                                             {"version", server.version()}};
                if (server.description())
                    serverInfo["description"] = *server.description();
                if (server.website_url())
                    serverInfo["websiteUrl"] = *server.website_url();
                if (server.icons())
                {
                    fastmcpp::Json icons_array = fastmcpp::Json::array();
                    for (const auto& icon : *server.icons())
                    {
                        fastmcpp::Json icon_json;
                        to_json(icon_json, icon);
                        icons_array.push_back(icon_json);
                    }
                    serverInfo["icons"] = icons_array;
                }
                fastmcpp::Json result_obj = {
                    {"protocolVersion", negotiated_version(params)},
                    {"capabilities", fastmcpp::Json{{"tools", fastmcpp::Json::object()}}},
                    {"serverInfo", serverInfo}};
                if (server.instructions().has_value())
                    result_obj["instructions"] = *server.instructions();
                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result_obj}};
            }

            if (method == "ping")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"}, {"id", id}, {"result", fastmcpp::Json::object()}};
            }

            if (method == "tools/list")
            {
                // A tools/list route on the server is authoritative (as in the tools_meta
                // overload); otherwise list the ToolManager's tools and let the server's
                // AfterHooks (tool injection, filtering) adjust the list.
                if (server.has_route("tools/list"))
                {
                    auto routed = server.handle("tools/list", params);
                    return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
                }
                fastmcpp::Json tools_array = fastmcpp::Json::array();
                for (const auto& name : tools.list_names())
                {
                    const auto& tool = tools.get(name);
                    std::string desc = tool.description() ? *tool.description() : "";
                    tools_array.push_back(make_tool_entry(
                        name, desc, tool.input_schema(), tool.title(), tool.icons(),
                        tool.output_schema(), tool.task_support(), tool.sequential(), tool.app(),
                        tool.meta(), tool.version(), tool.annotations(), tool.tags()));
                }
                fastmcpp::Json result = fastmcpp::Json{{"tools", tools_array}};
                server.apply_after_hooks("tools/list", params, result);
                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
            }

            if (method == "tools/call")
            {
                std::string name = params.value("name", "");
                fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                if (name.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing tool name");
                auto span = telemetry::server_span(
                    "tool " + name, "tools/call", server.name(), "tool", name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    // A server route (including tools injected by middleware) handles the call
                    // through Server::handle, so every BeforeHook and AfterHook applies.
                    if (server.has_route(name))
                    {
                        auto routed = server.handle(name, args);
                        const bool known = tools.has(name);
                        const fastmcpp::Json out_schema =
                            known ? tools.get(name).output_schema() : fastmcpp::Json();
                        fastmcpp::Json routed_payload = build_fastmcp_tool_result(
                            routed, !normalize_output_schema_for_mcp(out_schema).is_null(),
                            schema_has_wrap_result(out_schema));
                        return fastmcpp::Json{
                            {"jsonrpc", "2.0"}, {"id", id}, {"result", routed_payload}};
                    }
                    const auto& tool = tools.get(name, tool_version_pin(params));
                    bool has_output_schema =
                        !normalize_output_schema_for_mcp(tool.output_schema()).is_null();
                    bool wrap_result = schema_has_wrap_result(tool.output_schema());

                    auto result = tool.invoke(args);
                    fastmcpp::Json result_payload =
                        build_fastmcp_tool_result(result, has_output_schema, wrap_result);
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", result_payload}};
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    if (tools.report_tool_errors())
                        return tool_error_response(id, name, e, std::current_exception());
                    return jsonrpc_tool_error(id, e);
                }
            }

            if (method == "resources/read")
            {
                std::string uri = params.value("uri", "");
                auto span = telemetry::server_span(
                    "resource " + uri, "resources/read", server.name(), "resource", uri,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    auto routed = server.handle(method, params);
                    return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
                }
                catch (const InputRequired&)
                {
                    throw;
                }
                catch (...)
                {
                    if (span.active())
                        span.span().record_exception("resource read failed");
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", fastmcpp::Json{{"contents", fastmcpp::Json::array()}}}};
                }
            }

            if (method == "prompts/get")
            {
                std::string prompt_name = params.value("name", "");
                auto span = telemetry::server_span(
                    "prompt " + prompt_name, "prompts/get", server.name(), "prompt", prompt_name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    auto routed = server.handle(method, params);
                    return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
                }
                catch (const InputRequired&)
                {
                    throw;
                }
                catch (...)
                {
                    if (span.active())
                        span.span().record_exception("prompt get failed");
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", fastmcpp::Json{{"messages", fastmcpp::Json::array()}}}};
                }
            }

            if (method == "resources/list" || method == "prompts/list")
            {
                try
                {
                    auto routed = server.handle(method, params);
                    return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", routed}};
                }
                catch (...)
                {
                    if (method == "resources/list")
                        return fastmcpp::Json{
                            {"jsonrpc", "2.0"},
                            {"id", id},
                            {"result", fastmcpp::Json{{"resources", fastmcpp::Json::array()}}}};
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", fastmcpp::Json{{"prompts", fastmcpp::Json::array()}}}};
                }
            }

            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                 std::string("Method '") + method + "' not found");
        }
        catch (const fastmcpp::McpError& e)
        {
            return mcp_error_response(message.value("id", fastmcpp::Json()), e);
        }
        catch (const std::exception& e)
        {
            return jsonrpc_error(message.value("id", fastmcpp::Json()), kJsonRpcInternalError,
                                 e.what());
        }
    };
}

// Full MCP handler with tools, resources, and prompts support
std::function<fastmcpp::Json(const fastmcpp::Json&)>
make_mcp_handler(const std::string& server_name, const std::string& version,
                 const server::Server& server, const tools::ToolManager& tools,
                 const resources::ResourceManager& resources, const prompts::PromptManager& prompts,
                 const std::unordered_map<std::string, std::string>& descriptions)
{
    return [server_name, version, &server, &tools, &resources, &prompts,
            descriptions](const fastmcpp::Json& message) -> fastmcpp::Json
    {
        if (auto invalid = invalid_request_response(message))
            return *invalid;
        try
        {
            const auto id = message.contains("id") ? message.at("id") : fastmcpp::Json();
            std::string method = message.value("method", "");
            fastmcpp::Json params = message.value("params", fastmcpp::Json::object());
            const std::string session_id = extract_session_id(params);

            if (method == "initialize")
            {
                fastmcpp::Json serverInfo = {{"name", server.name()},
                                             {"version", server.version()}};
                if (server.description())
                    serverInfo["description"] = *server.description();
                if (server.website_url())
                    serverInfo["websiteUrl"] = *server.website_url();
                if (server.icons())
                {
                    fastmcpp::Json icons_array = fastmcpp::Json::array();
                    for (const auto& icon : *server.icons())
                    {
                        fastmcpp::Json icon_json;
                        to_json(icon_json, icon);
                        icons_array.push_back(icon_json);
                    }
                    serverInfo["icons"] = icons_array;
                }

                // Advertise capabilities for tools, resources, and prompts
                fastmcpp::Json capabilities = {{"tools", fastmcpp::Json::object()}};
                if (!resources.list().empty() || !resources.list_templates().empty())
                    capabilities["resources"] = fastmcpp::Json::object();
                if (!prompts.list().empty())
                    capabilities["prompts"] = fastmcpp::Json::object();

                fastmcpp::Json result_obj = {{"protocolVersion", negotiated_version(params)},
                                             {"capabilities", capabilities},
                                             {"serverInfo", serverInfo}};
                if (server.instructions().has_value())
                    result_obj["instructions"] = *server.instructions();
                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result_obj}};
            }

            if (method == "ping")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"}, {"id", id}, {"result", fastmcpp::Json::object()}};
            }

            if (method == "tools/list")
            {
                fastmcpp::Json tools_array = fastmcpp::Json::array();
                for (const auto& name : tools.list_names())
                {
                    const auto& tool = tools.get(name);
                    std::string desc = tool.description() ? *tool.description() : "";
                    tools_array.push_back(make_tool_entry(
                        name, desc, tool.input_schema(), tool.title(), tool.icons(),
                        tool.output_schema(), tool.task_support(), tool.sequential(), tool.app(),
                        tool.meta(), tool.version(), tool.annotations(), tool.tags()));
                }
                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", fastmcpp::Json{{"tools", tools_array}}}};
            }

            if (method == "tools/call")
            {
                std::string name = params.value("name", "");
                fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                if (name.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing tool name");
                auto span = telemetry::server_span(
                    "tool " + name, "tools/call", server.name(), "tool", name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    const auto& tool = tools.get(name, tool_version_pin(params));
                    bool has_output_schema =
                        !normalize_output_schema_for_mcp(tool.output_schema()).is_null();
                    bool wrap_result = schema_has_wrap_result(tool.output_schema());

                    auto result = tool.invoke(args);
                    fastmcpp::Json result_payload =
                        build_fastmcp_tool_result(result, has_output_schema, wrap_result);
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", result_payload}};
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    if (tools.report_tool_errors())
                        return tool_error_response(id, name, e, std::current_exception());
                    return jsonrpc_tool_error(id, e);
                }
            }

            // Resources support
            if (method == "resources/list")
            {
                fastmcpp::Json resources_array = fastmcpp::Json::array();
                for (const auto& res : util::versions::collapse(
                         resources.list(), [](const auto& item) { return item.uri; }))
                {
                    fastmcpp::Json res_json = {{"uri", res.uri}, {"name", res.name}};
                    if (res.description)
                        res_json["description"] = *res.description;
                    if (res.mime_type)
                        res_json["mimeType"] = *res.mime_type;
                    if (res.title)
                        res_json["title"] = *res.title;
                    if (res.annotations)
                        res_json["annotations"] = *res.annotations;
                    if (res.icons)
                    {
                        fastmcpp::Json icons_json = fastmcpp::Json::array();
                        for (const auto& icon : *res.icons)
                        {
                            fastmcpp::Json icon_obj = {{"src", icon.src}};
                            if (icon.mime_type)
                                icon_obj["mimeType"] = *icon.mime_type;
                            if (icon.sizes)
                                icon_obj["sizes"] = *icon.sizes;
                            icons_json.push_back(icon_obj);
                        }
                        res_json["icons"] = icons_json;
                    }
                    attach_meta_ui(res_json, res.app);
                    attach_fastmcp_meta(res_json, res.version, res.tags);
                    if (!res.available_versions.empty())
                        res_json["_meta"]["fastmcp"]["versions"] = res.available_versions;
                    resources_array.push_back(res_json);
                }
                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", fastmcpp::Json{{"resources", resources_array}}}};
            }

            // Resource templates support
            if (method == "resources/templates/list")
            {
                fastmcpp::Json templates_array = fastmcpp::Json::array();
                for (const auto& templ :
                     util::versions::collapse(resources.list_templates(),
                                              [](const auto& item) { return item.uri_template; }))
                {
                    fastmcpp::Json templ_json = {{"uriTemplate", templ.uri_template},
                                                 {"name", templ.name}};
                    if (templ.description)
                        templ_json["description"] = *templ.description;
                    if (templ.mime_type)
                        templ_json["mimeType"] = *templ.mime_type;
                    if (templ.title)
                        templ_json["title"] = *templ.title;
                    if (templ.annotations)
                        templ_json["annotations"] = *templ.annotations;
                    if (templ.icons)
                    {
                        fastmcpp::Json icons_json = fastmcpp::Json::array();
                        for (const auto& icon : *templ.icons)
                        {
                            fastmcpp::Json icon_obj = {{"src", icon.src}};
                            if (icon.mime_type)
                                icon_obj["mimeType"] = *icon.mime_type;
                            if (icon.sizes)
                                icon_obj["sizes"] = *icon.sizes;
                            icons_json.push_back(icon_obj);
                        }
                        templ_json["icons"] = icons_json;
                    }
                    attach_meta_ui(templ_json, templ.app);
                    templ_json["parameters"] =
                        templ.parameters.is_null() ? fastmcpp::Json::object() : templ.parameters;
                    attach_fastmcp_meta(templ_json, templ.version, templ.tags);
                    if (!templ.available_versions.empty())
                        templ_json["_meta"]["fastmcp"]["versions"] = templ.available_versions;
                    templates_array.push_back(templ_json);
                }
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", fastmcpp::Json{{"resourceTemplates", templates_array}}}};
            }

            if (method == "resources/read")
            {
                std::string uri = params.value("uri", "");
                if (uri.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing resource URI");
                // Strip trailing slashes
                while (!uri.empty() && uri.back() == '/')
                    uri.pop_back();
                auto span = telemetry::server_span(
                    "resource " + uri, "resources/read", server.name(), "resource", uri,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    auto content = resources.read(uri, params);
                    fastmcpp::Json content_json = {{"uri", content.uri}};
                    if (content.mime_type)
                        content_json["mimeType"] = *content.mime_type;

                    // Handle text vs binary content
                    if (std::holds_alternative<std::string>(content.data))
                    {
                        content_json["text"] = std::get<std::string>(content.data);
                    }
                    else
                    {
                        // Binary data - base64 encode
                        const auto& binary = std::get<std::vector<uint8_t>>(content.data);
                        static const char* b64_chars =
                            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                        std::string b64;
                        b64.reserve((binary.size() + 2) / 3 * 4);
                        for (size_t i = 0; i < binary.size(); i += 3)
                        {
                            uint32_t n = binary[i] << 16;
                            if (i + 1 < binary.size())
                                n |= binary[i + 1] << 8;
                            if (i + 2 < binary.size())
                                n |= binary[i + 2];
                            b64.push_back(b64_chars[(n >> 18) & 0x3F]);
                            b64.push_back(b64_chars[(n >> 12) & 0x3F]);
                            b64.push_back((i + 1 < binary.size()) ? b64_chars[(n >> 6) & 0x3F]
                                                                  : '=');
                            b64.push_back((i + 2 < binary.size()) ? b64_chars[n & 0x3F] : '=');
                        }
                        content_json["blob"] = b64;
                    }

                    fastmcpp::Json result_payload = {{"contents", {content_json}}};
                    apply_read_cache_hint(result_payload, content);
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", result_payload}};
                }
                catch (const NotFoundError&)
                {
                    return resource_not_found(id, uri);
                }
                catch (const std::exception& e)
                {
                    return jsonrpc_tool_error(id, e);
                }
            }

            // Prompts support
            if (method == "prompts/list")
            {
                fastmcpp::Json prompts_array = fastmcpp::Json::array();
                for (const auto& prompt : util::versions::collapse(
                         prompts.list(), [](const auto& item) { return item.name; }))
                    prompts_array.push_back(prompt_listing_entry(prompt));
                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", fastmcpp::Json{{"prompts", prompts_array}}}};
            }

            if (method == "prompts/get")
            {
                std::string name = params.value("name", "");
                if (name.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing prompt name");
                auto span = telemetry::server_span(
                    "prompt " + name, "prompts/get", server.name(), "prompt", name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                    auto messages =
                        prompts.render(name, args, util::versions::component_pin(params));

                    fastmcpp::Json messages_array = fastmcpp::Json::array();
                    for (const auto& msg : messages)
                    {
                        messages_array.push_back(
                            {{"role", msg.role}, {"content", msg.wire_content()}});
                    }

                    return fastmcpp::Json{{"jsonrpc", "2.0"},
                                          {"id", id},
                                          {"result", fastmcpp::Json{{"messages", messages_array}}}};
                }
                catch (const NotFoundError& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return prompt_not_found(id, name, e);
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_tool_error(id, e);
                }
            }

            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                 std::string("Method '") + method + "' not found");
        }
        catch (const fastmcpp::McpError& e)
        {
            return mcp_error_response(message.value("id", fastmcpp::Json()), e);
        }
        catch (const std::exception& e)
        {
            return jsonrpc_error(message.value("id", fastmcpp::Json()), kJsonRpcInternalError,
                                 e.what());
        }
    };
}

/// On a 2026-07-28 HTTP tools/call, check the request's `Mcp-Param-*` headers
/// against the called tool's listed input schema before anything else runs
/// (SEP-2243), answering a disagreement with -32020. A tool that is not listed
/// is left to dispatch to reject; a listing that fails skips the check.
static std::function<fastmcpp::Json(const fastmcpp::Json&)>
with_param_header_check(std::function<std::vector<client::ToolInfo>()> listing,
                        std::function<fastmcpp::Json(const fastmcpp::Json&)> inner)
{
    return [listing = std::move(listing),
            inner = std::move(inner)](const fastmcpp::Json& message) -> fastmcpp::Json
    {
        if (!message.is_object())
            return inner(message);
        auto method = message.find("method");
        auto params_it = message.find("params");
        if (method == message.end() || *method != "tools/call" || params_it == message.end() ||
            !params_it->is_object())
            return inner(message);
        const fastmcpp::Json& params = *params_it;
        auto headers = http_headers_of_request(params);
        if (!headers || !params.contains("name") || !params["name"].is_string())
            return inner(message);
        fastmcpp::Json arguments = fastmcpp::Json::object();
        if (params.contains("arguments") && !params["arguments"].is_null())
        {
            if (!params["arguments"].is_object())
                return inner(message);
            arguments = params["arguments"];
            if (arguments.contains("_meta"))
                arguments.erase("_meta");
        }
        const bool has_param_header =
            std::any_of(headers->begin(), headers->end(), [](const auto& header)
                        { return header.first.rfind("mcp-param-", 0) == 0; });
        if (arguments.empty() && !has_param_header)
            return inner(message);
        std::optional<fastmcpp::Json> schema;
        try
        {
            const std::string name = params["name"].get<std::string>();
            for (const auto& tool : listing())
                if (tool.name == name)
                {
                    schema = tool.inputSchema;
                    break;
                }
        }
        catch (const std::exception&)
        {
            return inner(message);
        }
        if (!schema)
            return inner(message);
        if (auto rejection = validate_mcp_param_headers(*schema, arguments, *headers))
            return jsonrpc_error(message.contains("id") ? message.at("id") : fastmcpp::Json(),
                                 kHeaderMismatch, *rejection);
        return inner(message);
    };
}

// Installs the facts about each request for code the handler calls.
static std::function<fastmcpp::Json(const fastmcpp::Json&)>
with_request_scope(const FastMCP& app, SessionAccessor session_accessor,
                   std::function<fastmcpp::Json(const fastmcpp::Json&)> inner)
{
    return [&app, session_accessor = std::move(session_accessor),
            inner = std::move(inner)](const fastmcpp::Json& message) -> fastmcpp::Json
    {
        if (!message.is_object() || !message.contains("method"))
            return inner(message);
        auto scope = std::make_shared<server::RequestScope>();
        scope->server = &app;
        const fastmcpp::Json params = message.value("params", fastmcpp::Json::object());
        if (message.contains("id") && !message["id"].is_null())
            scope->request_id =
                message["id"].is_string() ? message["id"].get<std::string>() : message["id"].dump();
        const std::string sid = params.is_object() ? extract_session_id(params) : std::string();
        if (!sid.empty())
        {
            scope->session_id = sid;
            if (session_accessor)
                scope->session = session_accessor(sid);
        }
        if (params.is_object())
        {
            if (params.contains("_meta") && params["_meta"].is_object())
                scope->meta = params["_meta"];
            if (message["method"] == "tools/call" && params.contains("name") &&
                params["name"].is_string())
                if (auto pin = tool_version_pin(params))
                    scope->tool_pin.emplace(params["name"].get<std::string>(), *pin);
            scope->modern = era_of_request(params) == protocol::Era::Modern;
            const std::string version = wire_version_of_request(params);
            if (!version.empty())
                scope->protocol_version = version;
        }
        if (auto transport = telemetry::current_network_transport())
            scope->transport = transport->transport == "pipe" ? "stdio" : "http";
        server::RequestScopeGuard guard(std::move(scope));
        return inner(message);
    };
}

// FastMCP handler - supports mounted apps with aggregation
/// Run the registered middleware pipeline around @p core. With no middleware
/// registered `core` is called directly.
static std::function<fastmcpp::Json(const fastmcpp::Json&)>
with_middleware(const FastMCP& app, std::function<fastmcpp::Json(const fastmcpp::Json&)> core,
                SessionAccessor session_accessor);

// Re-address the Prefab payload a tools/call answers with to the names this
// server lists its tools under, however the payload was produced.
static std::function<fastmcpp::Json(const fastmcpp::Json&)>
with_prefab_rebinding(const FastMCP& app,
                      std::function<fastmcpp::Json(const fastmcpp::Json&)> inner)
{
    return [&app, inner = std::move(inner)](const fastmcpp::Json& message) -> fastmcpp::Json
    {
        fastmcpp::Json response = inner(message);
        auto method = message.is_object() ? message.find("method") : message.end();
        if (!message.is_object() || method == message.end() || *method != "tools/call" ||
            !response.is_object())
            return response;
        auto result = response.find("result");
        if (result == response.end() || !result->is_object())
            return response;
        auto payload = result->find("structuredContent");
        if (payload == result->end() || !apps::payload_has_identities(*payload))
            return response;
        apps::rebind_payload_tool_names(*result, app.list_all_tools_info(true));
        return response;
    };
}

static std::function<fastmcpp::Json(const fastmcpp::Json&)>
with_middleware(const FastMCP& app, std::function<fastmcpp::Json(const fastmcpp::Json&)> core,
                SessionAccessor session_accessor)
{
    return [&app, core = std::move(core), session_accessor = std::move(session_accessor)](
               const fastmcpp::Json& message) -> fastmcpp::Json
    {
        if (auto invalid = invalid_request_response(message))
            return *invalid;
        if (!app.has_middleware())
            return core(message);

        server::MiddlewareContext ctx;
        ctx.server = &app;
        ctx.message = message;
        ctx.method = message.value("method", "");
        ctx.type = message.contains("id") ? "request" : "notification";
        ctx.timestamp = std::chrono::steady_clock::now();
        if (message.contains("id"))
            ctx.request_id = message.at("id").is_string() ? message.at("id").get<std::string>()
                                                          : message.at("id").dump();

        fastmcpp::Json params = message.value("params", fastmcpp::Json::object());
        const std::string sid = extract_session_id(params);
        if (!sid.empty() && session_accessor)
            ctx.session = session_accessor(sid);
        if (ctx.method == "tools/call")
            ctx.tool_name = params.value("name", "");
        else if (ctx.method == "resources/read")
            ctx.resource_uri = params.value("uri", "");
        else if (ctx.method == "prompts/get")
            ctx.prompt_name = params.value("name", "");

        if (ctx.method != "tools/call")
        {
            try
            {
                if (ctx.resource_uri)
                {
                    ctx.resource_uri = app.canonical_resource_uri(
                        *ctx.resource_uri, util::versions::component_pin(params));
                    ctx.message["params"]["uri"] = *ctx.resource_uri;
                }
                return app.middleware_pipeline()->execute(
                    ctx, [&core](const server::MiddlewareContext& c) { return core(c.message); });
            }
            catch (const fastmcpp::AuthorizationError& e)
            {
                return jsonrpc_error(message.contains("id") ? message.at("id") : fastmcpp::Json(),
                                     kJsonRpcInternalError, e.what());
            }
            catch (const fastmcpp::McpError& e)
            {
                return mcp_error_response(
                    message.contains("id") ? message.at("id") : fastmcpp::Json(), e);
            }
        }

        // A tool failure reaches the middleware as its exception (ValidationError,
        // NotFoundError for an unknown tool, fastmcpp::Error for anything else), and
        // becomes the isError result here, above the chain, when no middleware
        // answered it. An McpError a middleware raises stays a protocol error.
        const auto id = message.contains("id") ? message.at("id") : fastmcpp::Json();
        const std::string name = ctx.tool_name.value_or("");
        bool from_tool = false;
        try
        {
            return app.middleware_pipeline()->execute(
                ctx,
                [&core, &from_tool](const server::MiddlewareContext& c)
                {
                    try
                    {
                        return core(c.message);
                    }
                    catch (const ToolCallFailure& failure)
                    {
                        from_tool = true;
                        std::rethrow_exception(failure.error);
                    }
                });
        }
        catch (const fastmcpp::McpError& e)
        {
            return mcp_error_response(id, e);
        }
        catch (const fastmcpp::Error&)
        {
            return fastmcpp::Json{{"jsonrpc", "2.0"},
                                  {"id", id},
                                  {"result", tool_error_result(name, std::current_exception())}};
        }
        catch (const std::exception& e)
        {
            // An extension's own failure, as without middleware; a middleware's own
            // exception propagates as before.
            if (from_tool)
                return jsonrpc_tool_error(id, e);
            throw;
        }
    };
}

std::function<fastmcpp::Json(const fastmcpp::Json&)> make_mcp_handler(const FastMCP& app)
{
    return make_mcp_handler(app, SessionAccessor{});
}

std::function<fastmcpp::Json(const fastmcpp::Json&)>
make_mcp_handler(const FastMCP& app, SessionAccessor session_accessor)
{
    auto task_session_accessor = session_accessor;
    auto tasks = std::make_shared<TaskRegistry>(std::move(task_session_accessor));
    auto core = [&app, tasks, session_accessor](const fastmcpp::Json& message) -> fastmcpp::Json
    {
        try
        {
            const auto id = message.contains("id") ? message.at("id") : fastmcpp::Json();
            std::string method = message.value("method", "");
            fastmcpp::Json params = message.value("params", fastmcpp::Json::object());
            const std::string session_id = extract_session_id(params);

            if (method == "initialize")
            {
                if (!session_id.empty() && session_accessor)
                {
                    auto session = session_accessor(session_id);
                    if (session && params.contains("capabilities"))
                        session->set_capabilities(params["capabilities"]);
                }

                fastmcpp::Json serverInfo = {{"name", app.name()}, {"version", app.version()}};
                if (app.description())
                    serverInfo["description"] = *app.description();
                if (app.website_url())
                    serverInfo["websiteUrl"] = *app.website_url();
                if (app.icons())
                {
                    fastmcpp::Json icons_array = fastmcpp::Json::array();
                    for (const auto& icon : *app.icons())
                    {
                        fastmcpp::Json icon_json;
                        to_json(icon_json, icon);
                        icons_array.push_back(icon_json);
                    }
                    serverInfo["icons"] = icons_array;
                }

                // Advertise capabilities
                fastmcpp::Json capabilities = {{"tools", fastmcpp::Json::object()}};
                if (app_supports_tasks(app))
                    capabilities["tasks"] = tasks_capabilities();
                if (!app.list_all_resources().empty() || !app.list_all_templates().empty())
                    capabilities["resources"] = fastmcpp::Json::object();
                if (!app.list_prompt_components().empty())
                    capabilities["prompts"] = fastmcpp::Json::object();
                advertise_ui_extension(capabilities);
                advertise_extensions(capabilities, app, params);
                advertise_experimental(capabilities, app);
                advertise_listen(capabilities, app, params);
                advertise_completions(capabilities, app);

                fastmcpp::Json result_obj = {{"protocolVersion", negotiated_version(params)},
                                             {"capabilities", capabilities},
                                             {"serverInfo", serverInfo}};
                if (app.cache_hints() && era_of_request(params) == protocol::Era::Modern)
                    result_obj[kCacheHintKey] = {{"ttlMs", app.cache_hints()->first},
                                                 {"cacheScope", app.cache_hints()->second}};
                if (app.instructions().has_value())
                    result_obj["instructions"] = *app.instructions();
                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result_obj}};
            }

            if (method == "ping")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"}, {"id", id}, {"result", fastmcpp::Json::object()}};
            }

            if (method == "subscriptions/listen")
                return serve_listen(app, id, params);

            if (method == "completion/complete")
                return serve_completion(app, id, params);

            if (method == "tools/list")
            {
                fastmcpp::Json tools_array = fastmcpp::Json::array();
                for (const auto& tool_info : app.list_all_tools_info())
                    tools_array.push_back(fastmcp_tool_entry(tool_info));
                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", apply_pagination(tools_array, "tools", params,
                                                                  app.list_page_size())}};
            }

            if (method == "tools/call")
            {
                std::string name = params.value("name", "");
                fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                if (name.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing tool name");
                auto span = telemetry::server_span(
                    "tool " + name, "tools/call", app.name(), "tool", name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    if (!session_id.empty())
                    {
                        if (!args.contains("_meta") || !args["_meta"].is_object())
                            args["_meta"] = fastmcpp::Json::object();
                        args["_meta"]["session_id"] = session_id;
                        if (session_accessor)
                        {
                            auto session = session_accessor(session_id);
                            if (session)
                                inject_client_extensions_meta(args, *session);
                        }
                    }

                    bool has_output_schema = false;
                    bool wrap_result = false;
                    const auto found_tool = app.find_tool_info(name);
                    if (!version_matches(params, found_tool))
                        return jsonrpc_tool_error(id,
                                                  NotFoundError("Tool version not found: " + name));
                    if (const auto* tool_info = found_tool ? &*found_tool : nullptr)
                    {
                        has_output_schema =
                            tool_info->outputSchema &&
                            !normalize_output_schema_for_mcp(*tool_info->outputSchema).is_null();
                        if (has_output_schema)
                            wrap_result = schema_has_wrap_result(*tool_info->outputSchema);
                    }

                    // SEP-1686 task metadata is the handshake era's task mechanism; the
                    // sessionless era runs tasks through the tasks extension instead.
                    const bool modern_era = era_of_request(params) == protocol::Era::Modern;
                    int ttl_ms = 60000;
                    bool has_task_meta = false;
                    if (!modern_era && params.contains("_meta") && params["_meta"].is_object())
                    {
                        const auto& meta = params["_meta"];
                        auto it = meta.find("modelcontextprotocol.io/task");
                        if (it != meta.end() && it->is_object())
                        {
                            has_task_meta = true;
                            const auto& task_meta = *it;
                            if (task_meta.contains("ttl") && task_meta["ttl"].is_number_integer())
                                ttl_ms = task_meta["ttl"].get<int>();
                        }
                    }

                    auto support = find_tool_task_support(app, name);
                    const bool extension_runs_tasks =
                        modern_era && app.has_extension(server::kTasksExtensionId);
                    if (support && !extension_runs_tasks)
                    {
                        if (has_task_meta && *support == fastmcpp::TaskSupport::Forbidden)
                            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                                 "Task execution forbidden for tool: " + name);
                        if (!has_task_meta && *support == fastmcpp::TaskSupport::Required)
                            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                                 "Task execution required for tool: " + name);
                    }

                    if (has_task_meta)
                    {
                        // Validate args BEFORE creating task state so invalid args return
                        // -32602 immediately rather than spawning an orphaned task that only fails
                        // asynchronously.
                        for (const auto& np : app.list_all_tools())
                        {
                            if (np.first != name || !np.second)
                                continue;
                            try
                            {
                                np.second->validate_input_if_enabled(args);
                            }
                            catch (const std::exception& e)
                            {
                                if (span.active())
                                    span.span().record_exception(e.what());
                                return jsonrpc_tool_error(id, e);
                            }
                            break;
                        }

                        auto created =
                            tasks->create_task("tool", name, ttl_ms, extract_session_id(params));
                        std::string task_id = created.task_id;

                        tasks->enqueue_task(
                            task_id,
                            [&app, name, args, has_output_schema, wrap_result]() -> fastmcpp::Json
                            {
                                auto invoke_result = app.invoke_tool(name, args, false);
                                return build_fastmcp_tool_result(invoke_result, has_output_schema,
                                                                 wrap_result);
                            });

                        fastmcpp::Json task_meta = {
                            {"taskId", task_id},
                            {"status", "working"},
                            {"ttl", ttl_ms},
                            {"createdAt", created.created_at},
                            {"lastUpdatedAt", created.created_at},
                        };

                        fastmcpp::Json response_result = {
                            {"content", fastmcpp::Json::array()},
                            {"_meta",
                             fastmcpp::Json{
                                 {"modelcontextprotocol.io/task", task_meta},
                             }},
                        };

                        return fastmcpp::Json{
                            {"jsonrpc", "2.0"},
                            {"id", id},
                            {"result", response_result},
                        };
                    }

                    // Synchronous execution (no task metadata). Registered extensions
                    // intercept here, after middleware and before the tool body.
                    auto run_tool = [&app, name, has_output_schema,
                                     wrap_result](const fastmcpp::Json& call_args) -> fastmcpp::Json
                    {
                        return build_fastmcp_tool_result(app.invoke_tool(name, call_args),
                                                         has_output_schema, wrap_result);
                    };
                    // With middleware registered, a tool failure is thrown past
                    // this core so on_call_tool sees the typed exception; the
                    // isError result is applied above the chain.
                    if (app.has_middleware())
                    {
                        try
                        {
                            return fastmcpp::Json{
                                {"jsonrpc", "2.0"},
                                {"id", id},
                                {"result", invoke_tool_intercepted(app, name, args, params,
                                                                   run_tool, ToolErrors::Defer)},
                            };
                        }
                        catch (const InputRequired&)
                        {
                            throw;
                        }
                        catch (const std::exception& e)
                        {
                            if (span.active())
                                span.span().record_exception(e.what());
                            throw ToolCallFailure{std::current_exception()};
                        }
                    }
                    fastmcpp::Json result_payload = invoke_tool_intercepted(
                        app, name, args, params, run_tool, ToolErrors::Report);
                    if (span.active() && result_payload.value("isError", false))
                        span.span().record_exception(tool_error_text(result_payload));
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", result_payload},
                    };
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_tool_error(id, e);
                }
            }

            // Extension methods (SEP-2133) win over the built-in compat handlers
            // below on the era they are bound to.
            if (auto served = dispatch_extension_method(app, id, method, params))
                return *served;

            // The SEP-1686 task methods below belong to the handshake era; the
            // sessionless era serves tasks only through the tasks extension.
            if (method.rfind("tasks/", 0) == 0 && era_of_request(params) == protocol::Era::Modern)
                return make_error_response(id, kJsonRpcMethodNotFound, "Method not found", method);

            // Tasks protocol (SEP-1686 subset)
            if (method == "tasks/get")
            {
                std::string task_id = params.value("taskId", "");
                if (task_id.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing taskId");

                auto info = tasks->get_task(task_id);
                if (!info)
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Invalid taskId");

                fastmcpp::Json status_json = {
                    {"taskId", info->task_id},
                    {"status", mcp_status_from_internal(info->status)},
                };
                if (!info->created_at.empty())
                    status_json["createdAt"] = info->created_at;
                if (!info->last_updated_at.empty())
                    status_json["lastUpdatedAt"] = info->last_updated_at;
                status_json["ttl"] = info->ttl_ms;
                status_json["pollInterval"] = 1000;
                if (!info->status_message.empty())
                    status_json["statusMessage"] = info->status_message;

                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", status_json},
                };
            }

            if (method == "tasks/result")
            {
                std::string task_id = params.value("taskId", "");
                if (task_id.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing taskId");

                auto q = tasks->get_result(task_id);
                if (q.state == TaskRegistry::ResultState::NotFound)
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Invalid taskId");
                if (q.state == TaskRegistry::ResultState::NotReady)
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Task not completed");
                if (q.state == TaskRegistry::ResultState::Cancelled)
                    return jsonrpc_error(id, kJsonRpcInternalError,
                                         q.error_message.empty() ? "Task cancelled"
                                                                 : q.error_message);
                if (q.state == TaskRegistry::ResultState::Failed)
                    return jsonrpc_error(id, kJsonRpcInternalError,
                                         q.error_message.empty() ? "Task failed" : q.error_message);

                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", q.payload}};
            }

            if (method == "tasks/list")
            {
                fastmcpp::Json tasks_array = fastmcpp::Json::array();
                for (const auto& t : tasks->list_tasks())
                {
                    fastmcpp::Json t_json = {{"taskId", t.task_id},
                                             {"status", mcp_status_from_internal(t.status)}};
                    if (!t.created_at.empty())
                        t_json["createdAt"] = t.created_at;
                    if (!t.last_updated_at.empty())
                        t_json["lastUpdatedAt"] = t.last_updated_at;
                    t_json["ttl"] = t.ttl_ms;
                    t_json["pollInterval"] = 1000;
                    if (!t.status_message.empty())
                        t_json["statusMessage"] = t.status_message;
                    tasks_array.push_back(t_json);
                }

                fastmcpp::Json result = {{"tasks", tasks_array}, {"nextCursor", nullptr}};
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", result},
                };
            }

            if (method == "tasks/cancel")
            {
                std::string task_id = params.value("taskId", "");
                if (task_id.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing taskId");

                if (!tasks->cancel(task_id))
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Invalid taskId");

                auto info = tasks->get_task(task_id);
                if (!info)
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Invalid taskId");

                fastmcpp::Json result = {
                    {"taskId", info->task_id},
                    {"status", mcp_status_from_internal(info->status)},
                };
                if (!info->created_at.empty())
                    result["createdAt"] = info->created_at;
                if (!info->last_updated_at.empty())
                    result["lastUpdatedAt"] = info->last_updated_at;
                result["ttl"] = info->ttl_ms;
                result["pollInterval"] = 1000;
                if (!info->status_message.empty())
                    result["statusMessage"] = info->status_message;

                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", result},
                };
            }

            // Resources
            if (method == "resources/list")
            {
                fastmcpp::Json resources_array = fastmcpp::Json::array();
                for (const auto& res : app.list_all_resources())
                {
                    fastmcpp::Json res_json = {{"uri", res.uri}, {"name", res.name}};
                    if (res.description)
                        res_json["description"] = *res.description;
                    if (res.mime_type)
                        res_json["mimeType"] = *res.mime_type;
                    if (res.title)
                        res_json["title"] = *res.title;
                    if (res.annotations)
                        res_json["annotations"] = *res.annotations;
                    if (res.icons)
                    {
                        fastmcpp::Json icons_json = fastmcpp::Json::array();
                        for (const auto& icon : *res.icons)
                        {
                            fastmcpp::Json icon_obj = {{"src", icon.src}};
                            if (icon.mime_type)
                                icon_obj["mimeType"] = *icon.mime_type;
                            if (icon.sizes)
                                icon_obj["sizes"] = *icon.sizes;
                            icons_json.push_back(icon_obj);
                        }
                        res_json["icons"] = icons_json;
                    }
                    attach_meta_ui(res_json, res.app);
                    attach_fastmcp_meta(res_json, res.version, res.tags);
                    if (!res.available_versions.empty())
                        res_json["_meta"]["fastmcp"]["versions"] = res.available_versions;
                    resources_array.push_back(res_json);
                }
                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", apply_pagination(resources_array, "resources",
                                                                  params, app.list_page_size())}};
            }

            if (method == "resources/templates/list")
            {
                fastmcpp::Json templates_array = fastmcpp::Json::array();
                for (const auto& templ : app.list_all_templates())
                {
                    fastmcpp::Json templ_json = {{"uriTemplate", templ.uri_template},
                                                 {"name", templ.name}};
                    if (templ.description)
                        templ_json["description"] = *templ.description;
                    if (templ.mime_type)
                        templ_json["mimeType"] = *templ.mime_type;
                    if (templ.title)
                        templ_json["title"] = *templ.title;
                    if (templ.annotations)
                        templ_json["annotations"] = *templ.annotations;
                    if (templ.icons)
                    {
                        fastmcpp::Json icons_json = fastmcpp::Json::array();
                        for (const auto& icon : *templ.icons)
                        {
                            fastmcpp::Json icon_obj = {{"src", icon.src}};
                            if (icon.mime_type)
                                icon_obj["mimeType"] = *icon.mime_type;
                            if (icon.sizes)
                                icon_obj["sizes"] = *icon.sizes;
                            icons_json.push_back(icon_obj);
                        }
                        templ_json["icons"] = icons_json;
                    }
                    attach_meta_ui(templ_json, templ.app);
                    templ_json["parameters"] =
                        templ.parameters.is_null() ? fastmcpp::Json::object() : templ.parameters;
                    attach_fastmcp_meta(templ_json, templ.version, templ.tags);
                    if (!templ.available_versions.empty())
                        templ_json["_meta"]["fastmcp"]["versions"] = templ.available_versions;
                    templates_array.push_back(templ_json);
                }
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", apply_pagination(templates_array, "resourceTemplates", params,
                                                app.list_page_size())}};
            }

            if (method == "resources/read")
            {
                std::string uri = params.value("uri", "");
                if (uri.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing resource URI");
                while (!uri.empty() && uri.back() == '/')
                    uri.pop_back();
                auto span = telemetry::server_span(
                    "resource " + uri, "resources/read", app.name(), "resource", uri,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    int ttl_ms = 60000;
                    bool as_task = extract_task_ttl(params, ttl_ms);

                    auto support =
                        find_resource_task_support(app, uri, util::versions::component_pin(params));
                    if (support)
                    {
                        if (as_task && *support == fastmcpp::TaskSupport::Forbidden)
                            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                                 "Task execution forbidden for resource: " + uri);
                        if (!as_task && *support == fastmcpp::TaskSupport::Required)
                            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                                 "Task execution required for resource: " + uri);
                    }

                    if (as_task)
                    {
                        auto created =
                            tasks->create_task("resource", uri, ttl_ms, extract_session_id(params));
                        std::string task_id = created.task_id;

                        fastmcpp::Json params_for_task = params;
                        if (params_for_task.contains("_meta") &&
                            params_for_task["_meta"].is_object())
                            params_for_task["_meta"].erase("modelcontextprotocol.io/task");

                        tasks->enqueue_task(
                            task_id,
                            [&app, uri, params_for_task]() mutable -> fastmcpp::Json
                            {
                                auto content = app.read_resource(uri, params_for_task);
                                fastmcpp::Json content_json = {{"uri", content.uri}};
                                if (content.mime_type)
                                    content_json["mimeType"] = *content.mime_type;

                                if (std::holds_alternative<std::string>(content.data))
                                {
                                    content_json["text"] = std::get<std::string>(content.data);
                                }
                                else
                                {
                                    const auto& binary =
                                        std::get<std::vector<uint8_t>>(content.data);
                                    static const char* b64_chars =
                                        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz012345"
                                        "6789+/";
                                    std::string b64;
                                    b64.reserve((binary.size() + 2) / 3 * 4);
                                    for (size_t i = 0; i < binary.size(); i += 3)
                                    {
                                        uint32_t n = binary[i] << 16;
                                        if (i + 1 < binary.size())
                                            n |= binary[i + 1] << 8;
                                        if (i + 2 < binary.size())
                                            n |= binary[i + 2];
                                        b64.push_back(b64_chars[(n >> 18) & 0x3F]);
                                        b64.push_back(b64_chars[(n >> 12) & 0x3F]);
                                        b64.push_back((i + 1 < binary.size())
                                                          ? b64_chars[(n >> 6) & 0x3F]
                                                          : '=');
                                        b64.push_back((i + 2 < binary.size()) ? b64_chars[n & 0x3F]
                                                                              : '=');
                                    }
                                    content_json["blob"] = b64;
                                }
                                attach_resource_content_meta_ui(content_json, app, uri);

                                return fastmcpp::Json{
                                    {"contents", fastmcpp::Json::array({content_json})}};
                            });

                        fastmcpp::Json task_meta = {
                            {"taskId", task_id},
                            {"status", "working"},
                            {"ttl", ttl_ms},
                            {"createdAt", created.created_at},
                            {"lastUpdatedAt", created.created_at},
                        };

                        fastmcpp::Json response_result = {
                            {"contents", fastmcpp::Json::array()},
                            {"_meta",
                             fastmcpp::Json{
                                 {"modelcontextprotocol.io/task", task_meta},
                             }},
                        };

                        return fastmcpp::Json{
                            {"jsonrpc", "2.0"}, {"id", id}, {"result", response_result}};
                    }

                    auto content = app.read_resource(uri, params);
                    fastmcpp::Json content_json = {{"uri", content.uri}};
                    if (content.mime_type)
                        content_json["mimeType"] = *content.mime_type;

                    if (std::holds_alternative<std::string>(content.data))
                    {
                        content_json["text"] = std::get<std::string>(content.data);
                    }
                    else
                    {
                        const auto& binary = std::get<std::vector<uint8_t>>(content.data);
                        static const char* b64_chars =
                            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                        std::string b64;
                        b64.reserve((binary.size() + 2) / 3 * 4);
                        for (size_t i = 0; i < binary.size(); i += 3)
                        {
                            uint32_t n = binary[i] << 16;
                            if (i + 1 < binary.size())
                                n |= binary[i + 1] << 8;
                            if (i + 2 < binary.size())
                                n |= binary[i + 2];
                            b64.push_back(b64_chars[(n >> 18) & 0x3F]);
                            b64.push_back(b64_chars[(n >> 12) & 0x3F]);
                            b64.push_back((i + 1 < binary.size()) ? b64_chars[(n >> 6) & 0x3F]
                                                                  : '=');
                            b64.push_back((i + 2 < binary.size()) ? b64_chars[n & 0x3F] : '=');
                        }
                        content_json["blob"] = b64;
                    }
                    attach_resource_content_meta_ui(content_json, app, uri);

                    fastmcpp::Json result_payload =
                        fastmcpp::Json{{"contents", fastmcpp::Json::array({content_json})}};
                    apply_read_cache_hint(result_payload, content);

                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", result_payload}};
                }
                catch (const NotFoundError& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return resource_not_found(id, uri);
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_tool_error(id, e);
                }
            }

            // Prompts
            if (method == "prompts/list")
            {
                fastmcpp::Json prompts_array = fastmcpp::Json::array();
                for (const auto& prompt : app.list_prompt_components())
                    prompts_array.push_back(prompt_listing_entry(prompt));
                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", apply_pagination(prompts_array, "prompts", params,
                                                                  app.list_page_size())}};
            }

            if (method == "prompts/get")
            {
                std::string name = params.value("name", "");
                if (name.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing prompt name");
                auto span = telemetry::server_span(
                    "prompt " + name, "prompts/get", app.name(), "prompt", name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    int ttl_ms = 60000;
                    bool as_task = extract_task_ttl(params, ttl_ms);

                    auto support =
                        find_prompt_task_support(app, name, util::versions::component_pin(params));
                    if (support)
                    {
                        if (as_task && *support == fastmcpp::TaskSupport::Forbidden)
                            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                                 "Task execution forbidden for prompt: " + name);
                        if (!as_task && *support == fastmcpp::TaskSupport::Required)
                            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                                 "Task execution required for prompt: " + name);
                    }

                    if (as_task)
                    {
                        auto created =
                            tasks->create_task("prompt", name, ttl_ms, extract_session_id(params));
                        std::string task_id = created.task_id;

                        fastmcpp::Json args_for_task =
                            params.value("arguments", fastmcpp::Json::object());
                        tasks->enqueue_task(
                            task_id,
                            [&app, name, args_for_task,
                             pin = util::versions::component_pin(params)]() -> fastmcpp::Json
                            {
                                auto prompt_result =
                                    app.get_prompt_result(name, args_for_task, pin);
                                fastmcpp::Json messages_array = fastmcpp::Json::array();
                                for (const auto& msg : prompt_result.messages)
                                {
                                    messages_array.push_back(
                                        {{"role", msg.role}, {"content", msg.wire_content()}});
                                }

                                fastmcpp::Json result_payload = {{"messages", messages_array}};
                                if (prompt_result.description)
                                    result_payload["description"] = *prompt_result.description;
                                if (prompt_result.meta)
                                    result_payload["_meta"] = *prompt_result.meta;
                                return result_payload;
                            });

                        fastmcpp::Json task_meta = {
                            {"taskId", task_id},
                            {"status", "working"},
                            {"ttl", ttl_ms},
                            {"createdAt", created.created_at},
                            {"lastUpdatedAt", created.created_at},
                        };

                        fastmcpp::Json response_result = {
                            {"messages", fastmcpp::Json::array()},
                            {"_meta",
                             fastmcpp::Json{
                                 {"modelcontextprotocol.io/task", task_meta},
                             }},
                        };

                        return fastmcpp::Json{
                            {"jsonrpc", "2.0"}, {"id", id}, {"result", response_result}};
                    }

                    fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                    auto prompt_result =
                        app.get_prompt_result(name, args, util::versions::component_pin(params));

                    fastmcpp::Json messages_array = fastmcpp::Json::array();
                    for (const auto& msg : prompt_result.messages)
                    {
                        messages_array.push_back(
                            {{"role", msg.role}, {"content", msg.wire_content()}});
                    }

                    fastmcpp::Json result_payload = {{"messages", messages_array}};
                    if (prompt_result.description)
                        result_payload["description"] = *prompt_result.description;
                    if (prompt_result.meta)
                        result_payload["_meta"] = *prompt_result.meta;

                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", result_payload}};
                }
                catch (const NotFoundError& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return prompt_not_found(id, name, e);
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_tool_error(id, e);
                }
            }

            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                 std::string("Method '") + method + "' not found");
        }
        catch (const fastmcpp::McpError& e)
        {
            return mcp_error_response(message.value("id", fastmcpp::Json()), e);
        }
        catch (const std::exception& e)
        {
            return jsonrpc_error(message.value("id", fastmcpp::Json()), kJsonRpcInternalError,
                                 e.what());
        }
    };

    auto scope_accessor = session_accessor;
    return with_request_scope(
        app, std::move(scope_accessor),
        with_param_header_check(
            [&app] { return app.list_all_tools_info(); },
            with_prefab_rebinding(
                app, with_middleware(app, std::move(core), std::move(session_accessor)))));
}

// ProxyApp handler - supports proxying to backend server
std::function<fastmcpp::Json(const fastmcpp::Json&)> make_mcp_handler(const ProxyApp& app)
{
    return with_param_header_check(
        [&app] { return app.list_all_tools(); },
        [&app](const fastmcpp::Json& message) -> fastmcpp::Json
        {
            if (auto invalid = invalid_request_response(message))
                return *invalid;
            try
            {
                const auto id = message.contains("id") ? message.at("id") : fastmcpp::Json();
                std::string method = message.value("method", "");
                fastmcpp::Json params = message.value("params", fastmcpp::Json::object());
                const std::string session_id = extract_session_id(params);

                if (method == "initialize")
                {
                    fastmcpp::Json serverInfo = {{"name", app.name()}, {"version", app.version()}};

                    // When configured (ProxyAppOptions::validate_on_initialize), forward the
                    // inbound initialize to the upstream so an unreachable backend surfaces as
                    // a JSON-RPC error here instead of failing later on the first tools/list.
                    if (app.validate_on_initialize())
                    {
                        try
                        {
                            auto upstream = app.get_client();
                            upstream.initialize();
                        }
                        catch (const std::exception& e)
                        {
                            return jsonrpc_error(id, kJsonRpcInternalError, e.what());
                        }
                    }

                    // Advertise capabilities
                    fastmcpp::Json capabilities = {{"tools", fastmcpp::Json::object()}};
                    if (!app.list_all_resources().empty() ||
                        !app.list_all_resource_templates().empty())
                        capabilities["resources"] = fastmcpp::Json::object();
                    if (!app.list_all_prompts().empty())
                        capabilities["prompts"] = fastmcpp::Json::object();
                    advertise_ui_extension(capabilities);
                    // Note: ProxyApp does not propagate experimental_capabilities (that field is
                    // FastMCP-only); skip advertise_experimental here intentionally.

                    fastmcpp::Json result_obj = {{"protocolVersion", negotiated_version(params)},
                                                 {"capabilities", capabilities},
                                                 {"serverInfo", serverInfo}};
                    if (app.instructions().has_value())
                        result_obj["instructions"] = *app.instructions();
                    return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result_obj}};
                }

                if (method == "ping")
                {
                    auto upstream = app.get_client();
                    if (!upstream.server_info())
                        upstream.connect();
                    upstream.call(upstream.is_modern() ? "server/discover" : "ping",
                                  fastmcpp::Json::object());
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", fastmcpp::Json::object()}};
                }

                // Tools
                if (method == "tools/list")
                {
                    fastmcpp::Json tools_array = fastmcpp::Json::array();
                    for (const auto& tool : app.list_all_tools())
                    {
                        fastmcpp::Json tool_json = {{"name", tool.name},
                                                    {"inputSchema", tool.inputSchema}};
                        if (tool.description)
                            tool_json["description"] = *tool.description;
                        if (tool.title)
                            tool_json["title"] = *tool.title;
                        if (tool.outputSchema)
                            tool_json["outputSchema"] = *tool.outputSchema;
                        if (tool.execution)
                            tool_json["execution"] = *tool.execution;
                        if (tool.icons)
                        {
                            fastmcpp::Json icons_array = fastmcpp::Json::array();
                            for (const auto& icon : *tool.icons)
                            {
                                fastmcpp::Json icon_json;
                                to_json(icon_json, icon);
                                icons_array.push_back(icon_json);
                            }
                            tool_json["icons"] = icons_array;
                        }
                        attach_meta_ui(tool_json, tool.app, tool._meta);
                        attach_fastmcp_meta(tool_json, tool.version, meta_tags(tool._meta));
                        tools_array.push_back(tool_json);
                    }
                    return fastmcpp::Json{{"jsonrpc", "2.0"},
                                          {"id", id},
                                          {"result", fastmcpp::Json{{"tools", tools_array}}}};
                }

                if (method == "tools/call")
                {
                    std::string name = params.value("name", "");
                    fastmcpp::Json arguments = params.value("arguments", fastmcpp::Json::object());
                    if (name.empty())
                        return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing tool name");
                    auto span = telemetry::server_span(
                        "tool " + name, "tools/call", app.name(), "tool", name,
                        extract_request_meta(params),
                        session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                    try
                    {
                        auto result =
                            app.invoke_tool(name, arguments, true, tool_version_pin(params));

                        // Convert result to JSON-RPC response
                        fastmcpp::Json content_array = fastmcpp::Json::array();
                        for (const auto& content : result.content)
                        {
                            if (auto* text = std::get_if<client::TextContent>(&content))
                            {
                                content_array.push_back({{"type", "text"}, {"text", text->text}});
                            }
                            else if (auto* img = std::get_if<client::ImageContent>(&content))
                            {
                                fastmcpp::Json img_json = {{"type", "image"},
                                                           {"data", img->data},
                                                           {"mimeType", img->mimeType}};
                                content_array.push_back(img_json);
                            }
                            else if (auto* res =
                                         std::get_if<client::EmbeddedResourceContent>(&content))
                            {
                                fastmcpp::Json res_json = {{"type", "resource"}, {"uri", res->uri}};
                                if (!res->text.empty())
                                    res_json["text"] = res->text;
                                if (res->blob)
                                    res_json["blob"] = *res->blob;
                                if (res->mimeType)
                                    res_json["mimeType"] = *res->mimeType;
                                content_array.push_back(res_json);
                            }
                        }

                        fastmcpp::Json response_result = {{"content", content_array}};
                        if (result.isError)
                            response_result["isError"] = true;
                        if (result.structuredContent)
                            response_result["structuredContent"] = *result.structuredContent;

                        return fastmcpp::Json{
                            {"jsonrpc", "2.0"}, {"id", id}, {"result", response_result}};
                    }
                    catch (const NotFoundError& e)
                    {
                        return jsonrpc_error(id, kJsonRpcInvalidParams, e.what());
                    }
                    catch (const std::exception& e)
                    {
                        if (span.active())
                            span.span().record_exception(e.what());
                        return jsonrpc_error(id, kJsonRpcInternalError, e.what());
                    }
                }

                // Resources
                if (method == "resources/list")
                {
                    fastmcpp::Json resources_array = fastmcpp::Json::array();
                    for (const auto& res : app.list_all_resources())
                    {
                        fastmcpp::Json res_json = {{"uri", res.uri}, {"name", res.name}};
                        if (res.description)
                            res_json["description"] = *res.description;
                        if (res.mimeType)
                            res_json["mimeType"] = *res.mimeType;
                        if (res.title)
                            res_json["title"] = *res.title;
                        if (res.annotations)
                            res_json["annotations"] = *res.annotations;
                        if (res.icons && !res.icons->empty())
                        {
                            fastmcpp::Json icons_json = fastmcpp::Json::array();
                            for (const auto& icon : *res.icons)
                            {
                                fastmcpp::Json icon_obj = {{"src", icon.src}};
                                if (icon.mime_type)
                                    icon_obj["mimeType"] = *icon.mime_type;
                                if (icon.sizes)
                                    icon_obj["sizes"] = *icon.sizes;
                                icons_json.push_back(icon_obj);
                            }
                            res_json["icons"] = icons_json;
                        }
                        attach_meta_ui(res_json, res.app, res._meta);
                        attach_fastmcp_meta(res_json, res.version, meta_tags(res._meta));
                        resources_array.push_back(res_json);
                    }
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", fastmcpp::Json{{"resources", resources_array}}}};
                }

                if (method == "resources/templates/list")
                {
                    fastmcpp::Json templates_array = fastmcpp::Json::array();
                    for (const auto& templ : app.list_all_resource_templates())
                    {
                        fastmcpp::Json templ_json = {{"uriTemplate", templ.uriTemplate},
                                                     {"name", templ.name}};
                        if (templ.description)
                            templ_json["description"] = *templ.description;
                        if (templ.mimeType)
                            templ_json["mimeType"] = *templ.mimeType;
                        if (templ.title)
                            templ_json["title"] = *templ.title;
                        if (templ.annotations)
                            templ_json["annotations"] = *templ.annotations;
                        if (templ.icons && !templ.icons->empty())
                        {
                            fastmcpp::Json icons_json = fastmcpp::Json::array();
                            for (const auto& icon : *templ.icons)
                            {
                                fastmcpp::Json icon_obj = {{"src", icon.src}};
                                if (icon.mime_type)
                                    icon_obj["mimeType"] = *icon.mime_type;
                                if (icon.sizes)
                                    icon_obj["sizes"] = *icon.sizes;
                                icons_json.push_back(icon_obj);
                            }
                            templ_json["icons"] = icons_json;
                        }
                        attach_meta_ui(templ_json, templ.app, templ._meta);
                        if (templ.parameters)
                            templ_json["parameters"] = *templ.parameters;
                        else
                            templ_json["parameters"] = fastmcpp::Json::object();
                        attach_fastmcp_meta(templ_json, templ.version, meta_tags(templ._meta));
                        templates_array.push_back(templ_json);
                    }
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", fastmcpp::Json{{"resourceTemplates", templates_array}}}};
                }

                if (method == "resources/read")
                {
                    std::string uri = params.value("uri", "");
                    if (uri.empty())
                        return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing resource URI");
                    auto span = telemetry::server_span(
                        "resource " + uri, "resources/read", app.name(), "resource", uri,
                        extract_request_meta(params),
                        session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                    try
                    {
                        auto result = app.read_resource(uri, util::versions::component_pin(params));

                        fastmcpp::Json contents_array = fastmcpp::Json::array();
                        for (const auto& content : result.contents)
                        {
                            if (auto* text_content =
                                    std::get_if<client::TextResourceContent>(&content))
                            {
                                fastmcpp::Json content_json = {{"uri", text_content->uri}};
                                if (text_content->mimeType)
                                    content_json["mimeType"] = *text_content->mimeType;
                                content_json["text"] = text_content->text;
                                if (text_content->_meta)
                                    content_json["_meta"] = *text_content->_meta;
                                contents_array.push_back(content_json);
                            }
                            else if (auto* blob_content =
                                         std::get_if<client::BlobResourceContent>(&content))
                            {
                                fastmcpp::Json content_json = {{"uri", blob_content->uri}};
                                if (blob_content->mimeType)
                                    content_json["mimeType"] = *blob_content->mimeType;
                                content_json["blob"] = blob_content->blob;
                                if (blob_content->_meta)
                                    content_json["_meta"] = *blob_content->_meta;
                                contents_array.push_back(content_json);
                            }
                        }

                        return fastmcpp::Json{
                            {"jsonrpc", "2.0"},
                            {"id", id},
                            {"result", fastmcpp::Json{{"contents", contents_array}}}};
                    }
                    catch (const NotFoundError& e)
                    {
                        if (span.active())
                            span.span().record_exception(e.what());
                        return resource_not_found(id, uri);
                    }
                    catch (const fastmcpp::ValidationError& e)
                    {
                        // An unconvertible argument is a client error.
                        if (span.active())
                            span.span().record_exception(e.what());
                        return jsonrpc_error(id, kJsonRpcInvalidParams, e.what());
                    }
                    catch (const std::exception& e)
                    {
                        if (span.active())
                            span.span().record_exception(e.what());
                        return jsonrpc_error(id, kJsonRpcInternalError, e.what());
                    }
                }

                // Prompts
                if (method == "prompts/list")
                {
                    fastmcpp::Json prompts_array = fastmcpp::Json::array();
                    for (const auto& prompt : app.list_all_prompts())
                    {
                        fastmcpp::Json prompt_json = {{"name", prompt.name}};
                        if (prompt.description)
                            prompt_json["description"] = *prompt.description;
                        if (prompt.arguments)
                        {
                            fastmcpp::Json args_array = fastmcpp::Json::array();
                            for (const auto& arg : *prompt.arguments)
                            {
                                fastmcpp::Json arg_json = {{"name", arg.name},
                                                           {"required", arg.required}};
                                if (arg.description)
                                    arg_json["description"] = *arg.description;
                                args_array.push_back(arg_json);
                            }
                            prompt_json["arguments"] = args_array;
                        }
                        if (prompt._meta)
                            prompt_json["_meta"] = *prompt._meta;
                        attach_fastmcp_meta(prompt_json, prompt.version, meta_tags(prompt._meta));
                        prompts_array.push_back(prompt_json);
                    }
                    return fastmcpp::Json{{"jsonrpc", "2.0"},
                                          {"id", id},
                                          {"result", fastmcpp::Json{{"prompts", prompts_array}}}};
                }

                if (method == "prompts/get")
                {
                    std::string name = params.value("name", "");
                    if (name.empty())
                        return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing prompt name");
                    auto span = telemetry::server_span(
                        "prompt " + name, "prompts/get", app.name(), "prompt", name,
                        extract_request_meta(params),
                        session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                    try
                    {
                        fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                        auto result =
                            app.get_prompt(name, args, util::versions::component_pin(params));

                        fastmcpp::Json messages_array = fastmcpp::Json::array();
                        for (const auto& msg : result.messages)
                        {
                            fastmcpp::Json content_array = fastmcpp::Json::array();
                            for (const auto& content : msg.content)
                            {
                                if (auto* text = std::get_if<client::TextContent>(&content))
                                    content_array.push_back(
                                        {{"type", "text"}, {"text", text->text}});
                                else if (auto* link =
                                             std::get_if<client::ResourceLinkContent>(&content))
                                    content_array.push_back(link->link);
                                else if (auto* img = std::get_if<client::ImageContent>(&content))
                                {
                                    content_array.push_back({{"type", "image"},
                                                             {"data", img->data},
                                                             {"mimeType", img->mimeType}});
                                }
                                else if (auto* res =
                                             std::get_if<client::EmbeddedResourceContent>(&content))
                                {
                                    fastmcpp::Json res_json = {{"type", "resource"},
                                                               {"uri", res->uri}};
                                    if (!res->text.empty())
                                        res_json["text"] = res->text;
                                    if (res->blob)
                                        res_json["blob"] = *res->blob;
                                    content_array.push_back(res_json);
                                }
                            }

                            std::string role_str =
                                (msg.role == client::Role::Assistant) ? "assistant" : "user";
                            fastmcpp::Json content_val =
                                (content_array.size() == 1) ? content_array[0] : content_array;
                            messages_array.push_back(
                                {{"role", role_str}, {"content", content_val}});
                        }

                        fastmcpp::Json response_result = {{"messages", messages_array}};
                        if (result.description)
                            response_result["description"] = *result.description;

                        return fastmcpp::Json{
                            {"jsonrpc", "2.0"}, {"id", id}, {"result", response_result}};
                    }
                    catch (const NotFoundError& e)
                    {
                        if (span.active())
                            span.span().record_exception(e.what());
                        return prompt_not_found(id, name, e);
                    }
                    catch (const fastmcpp::ValidationError& e)
                    {
                        // An unconvertible argument is a client error.
                        if (span.active())
                            span.span().record_exception(e.what());
                        return jsonrpc_error(id, kJsonRpcInvalidParams, e.what());
                    }
                    catch (const std::exception& e)
                    {
                        if (span.active())
                            span.span().record_exception(e.what());
                        return jsonrpc_error(id, kJsonRpcInternalError, e.what());
                    }
                }

                return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                     std::string("Method '") + method + "' not found");
            }
            catch (const fastmcpp::McpError& e)
            {
                return mcp_error_response(message.value("id", fastmcpp::Json()), e);
            }
            catch (const std::exception& e)
            {
                return jsonrpc_error(message.value("id", fastmcpp::Json()), kJsonRpcInternalError,
                                     e.what());
            }
        });
}

// Helper to create a SamplingCallback from a ServerSession
static server::SamplingCallback
make_sampling_callback(std::shared_ptr<server::ServerSession> session)
{
    if (!session)
        return nullptr;

    return [session](const std::vector<server::SamplingMessage>& messages,
                     const server::SamplingParams& params) -> server::SamplingResult
    {
        // Build sampling/createMessage request
        fastmcpp::Json messages_json = fastmcpp::Json::array();
        for (const auto& msg : messages)
        {
            messages_json.push_back(
                {{"role", msg.role}, {"content", {{"type", "text"}, {"text", msg.content}}}});
        }

        fastmcpp::Json request_params = {{"messages", messages_json}};

        // Add optional parameters
        if (params.system_prompt)
            request_params["systemPrompt"] = *params.system_prompt;
        if (params.temperature)
            request_params["temperature"] = *params.temperature;
        if (params.max_tokens)
            request_params["maxTokens"] = *params.max_tokens;
        if (params.model_preferences)
        {
            fastmcpp::Json prefs = fastmcpp::Json::array();
            for (const auto& pref : *params.model_preferences)
                prefs.push_back(pref);
            request_params["modelPreferences"] = {{"hints", prefs}};
        }

        // Send request and wait for response
        auto response = session->send_request("sampling/createMessage", request_params);

        // Parse response
        server::SamplingResult result;
        if (response.contains("content"))
        {
            const auto& content = response["content"];
            result.type = content.value("type", "text");
            result.content = content.value("text", "");
            if (content.contains("mimeType"))
                result.mime_type = content["mimeType"].get<std::string>();
        }

        return result;
    };
}

std::function<fastmcpp::Json(const fastmcpp::Json&)>
make_mcp_handler_with_sampling(const FastMCP& app, SessionAccessor session_accessor)
{
    auto core = [&app, session_accessor](const fastmcpp::Json& message) -> fastmcpp::Json
    {
        if (auto invalid = invalid_request_response(message))
            return *invalid;
        try
        {
            const auto id = message.contains("id") ? message.at("id") : fastmcpp::Json();
            std::string method = message.value("method", "");
            fastmcpp::Json params = message.value("params", fastmcpp::Json::object());

            // Extract session_id for sampling support
            const std::string session_id = extract_session_id(params);

            if (method == "initialize")
            {
                // Store client capabilities in session for later use
                if (!session_id.empty())
                {
                    auto session = session_accessor(session_id);
                    if (session && params.contains("capabilities"))
                        session->set_capabilities(params["capabilities"]);
                }

                fastmcpp::Json serverInfo = {{"name", app.name()}, {"version", app.version()}};
                if (app.description())
                    serverInfo["description"] = *app.description();
                if (app.website_url())
                    serverInfo["websiteUrl"] = *app.website_url();
                if (app.icons())
                {
                    fastmcpp::Json icons_array = fastmcpp::Json::array();
                    for (const auto& icon : *app.icons())
                    {
                        fastmcpp::Json icon_json;
                        to_json(icon_json, icon);
                        icons_array.push_back(icon_json);
                    }
                    serverInfo["icons"] = icons_array;
                }

                // Advertise capabilities including sampling
                fastmcpp::Json capabilities = {
                    {"tools", fastmcpp::Json::object()},
                    {"sampling", fastmcpp::Json::object()} // We support sampling
                };
                if (app_supports_tasks(app))
                    capabilities["tasks"] = tasks_capabilities();
                if (!app.list_all_resources().empty() || !app.list_all_templates().empty())
                    capabilities["resources"] = fastmcpp::Json::object();
                if (!app.list_prompt_components().empty())
                    capabilities["prompts"] = fastmcpp::Json::object();
                advertise_ui_extension(capabilities);
                advertise_extensions(capabilities, app, params);
                advertise_experimental(capabilities, app);
                advertise_listen(capabilities, app, params);
                advertise_completions(capabilities, app);

                fastmcpp::Json result_obj = {{"protocolVersion", negotiated_version(params)},
                                             {"capabilities", capabilities},
                                             {"serverInfo", serverInfo}};
                if (app.cache_hints() && era_of_request(params) == protocol::Era::Modern)
                    result_obj[kCacheHintKey] = {{"ttlMs", app.cache_hints()->first},
                                                 {"cacheScope", app.cache_hints()->second}};
                if (app.instructions().has_value())
                    result_obj["instructions"] = *app.instructions();
                return fastmcpp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result_obj}};
            }

            if (method == "ping")
            {
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"}, {"id", id}, {"result", fastmcpp::Json::object()}};
            }

            if (method == "subscriptions/listen")
                return serve_listen(app, id, params);

            if (method == "completion/complete")
                return serve_completion(app, id, params);

            if (method == "tools/list")
            {
                fastmcpp::Json tools_array = fastmcpp::Json::array();
                for (const auto& tool_info : app.list_all_tools_info())
                    tools_array.push_back(fastmcp_tool_entry(tool_info));
                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", apply_pagination(tools_array, "tools", params,
                                                                  app.list_page_size())}};
            }

            if (method == "tools/call")
            {
                std::string name = params.value("name", "");
                fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                if (name.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing tool name");
                auto span = telemetry::server_span(
                    "tool " + name, "tools/call", app.name(), "tool", name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));

                bool has_output_schema = false;
                bool wrap_result = false;
                const auto found_tool = app.find_tool_info(name);
                if (!version_matches(params, found_tool))
                    return jsonrpc_tool_error(id, NotFoundError("Tool version not found: " + name));
                if (const auto* tool_info = found_tool ? &*found_tool : nullptr)
                {
                    has_output_schema =
                        tool_info->outputSchema &&
                        !normalize_output_schema_for_mcp(*tool_info->outputSchema).is_null();
                    if (has_output_schema)
                        wrap_result = schema_has_wrap_result(*tool_info->outputSchema);
                }

                // Inject _meta with session_id and sampling callback into args
                // This allows tools to access sampling via Context
                if (!session_id.empty())
                {
                    // Preserve any client-provided `arguments._meta` members and only
                    // add/overwrite session_id, rather than replacing the whole object (which
                    // dropped every member except session_id). Same as the non-sampling
                    // tools/call handler above.
                    if (!args.contains("_meta") || !args["_meta"].is_object())
                        args["_meta"] = fastmcpp::Json::object();
                    args["_meta"]["session_id"] = session_id;

                    // Get session and create sampling callback
                    auto session = session_accessor(session_id);
                    if (session)
                    {
                        // Store sampling context that tool can access
                        args["_meta"]["sampling_enabled"] = true;
                        inject_client_extensions_meta(args, *session);
                    }
                }

                try
                {
                    auto run_tool = [&app, name, has_output_schema,
                                     wrap_result](const fastmcpp::Json& call_args)
                    {
                        return build_fastmcp_tool_result(app.invoke_tool(name, call_args),
                                                         has_output_schema, wrap_result);
                    };
                    if (app.has_middleware())
                    {
                        try
                        {
                            return fastmcpp::Json{
                                {"jsonrpc", "2.0"},
                                {"id", id},
                                {"result", invoke_tool_intercepted(app, name, args, params,
                                                                   run_tool, ToolErrors::Defer)},
                            };
                        }
                        catch (const InputRequired&)
                        {
                            throw;
                        }
                        catch (const std::exception& e)
                        {
                            if (span.active())
                                span.span().record_exception(e.what());
                            throw ToolCallFailure{std::current_exception()};
                        }
                    }
                    fastmcpp::Json result_payload = invoke_tool_intercepted(
                        app, name, args, params, run_tool, ToolErrors::Report);
                    if (span.active() && result_payload.value("isError", false))
                        span.span().record_exception(tool_error_text(result_payload));
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", result_payload}};
                }
                catch (const fastmcpp::McpError& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return mcp_error_response(id, e);
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_error(id, kJsonRpcInternalError, e.what());
                }
            }

            // Forward other methods to base handler
            // (resources, prompts, etc. - use the same logic as make_mcp_handler(McpApp))

            // Resources
            if (method == "resources/list")
            {
                fastmcpp::Json resources_array = fastmcpp::Json::array();
                for (const auto& res : app.list_all_resources())
                {
                    fastmcpp::Json res_json = {{"uri", res.uri}, {"name", res.name}};
                    if (res.description)
                        res_json["description"] = *res.description;
                    if (res.mime_type)
                        res_json["mimeType"] = *res.mime_type;
                    if (res.title)
                        res_json["title"] = *res.title;
                    if (res.annotations)
                        res_json["annotations"] = *res.annotations;
                    if (res.icons)
                    {
                        fastmcpp::Json icons_json = fastmcpp::Json::array();
                        for (const auto& icon : *res.icons)
                        {
                            fastmcpp::Json icon_obj = {{"src", icon.src}};
                            if (icon.mime_type)
                                icon_obj["mimeType"] = *icon.mime_type;
                            if (icon.sizes)
                                icon_obj["sizes"] = *icon.sizes;
                            icons_json.push_back(icon_obj);
                        }
                        res_json["icons"] = icons_json;
                    }
                    attach_meta_ui(res_json, res.app);
                    attach_fastmcp_meta(res_json, res.version, res.tags);
                    if (!res.available_versions.empty())
                        res_json["_meta"]["fastmcp"]["versions"] = res.available_versions;
                    resources_array.push_back(res_json);
                }
                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", apply_pagination(resources_array, "resources",
                                                                  params, app.list_page_size())}};
            }

            if (method == "resources/templates/list")
            {
                fastmcpp::Json templates_array = fastmcpp::Json::array();
                for (const auto& templ : app.list_all_templates())
                {
                    fastmcpp::Json templ_json = {{"uriTemplate", templ.uri_template},
                                                 {"name", templ.name}};
                    if (templ.description)
                        templ_json["description"] = *templ.description;
                    if (templ.mime_type)
                        templ_json["mimeType"] = *templ.mime_type;
                    if (templ.title)
                        templ_json["title"] = *templ.title;
                    if (templ.annotations)
                        templ_json["annotations"] = *templ.annotations;
                    if (templ.icons)
                    {
                        fastmcpp::Json icons_json = fastmcpp::Json::array();
                        for (const auto& icon : *templ.icons)
                        {
                            fastmcpp::Json icon_obj = {{"src", icon.src}};
                            if (icon.mime_type)
                                icon_obj["mimeType"] = *icon.mime_type;
                            if (icon.sizes)
                                icon_obj["sizes"] = *icon.sizes;
                            icons_json.push_back(icon_obj);
                        }
                        templ_json["icons"] = icons_json;
                    }
                    attach_meta_ui(templ_json, templ.app);
                    templ_json["parameters"] =
                        templ.parameters.is_null() ? fastmcpp::Json::object() : templ.parameters;
                    attach_fastmcp_meta(templ_json, templ.version, templ.tags);
                    if (!templ.available_versions.empty())
                        templ_json["_meta"]["fastmcp"]["versions"] = templ.available_versions;
                    templates_array.push_back(templ_json);
                }
                return fastmcpp::Json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", apply_pagination(templates_array, "resourceTemplates", params,
                                                app.list_page_size())}};
            }

            if (method == "resources/read")
            {
                std::string uri = params.value("uri", "");
                if (uri.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing resource URI");
                while (!uri.empty() && uri.back() == '/')
                    uri.pop_back();
                auto span = telemetry::server_span(
                    "resource " + uri, "resources/read", app.name(), "resource", uri,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    auto content = app.read_resource(uri, params);
                    fastmcpp::Json content_json = {{"uri", content.uri}};
                    if (content.mime_type)
                        content_json["mimeType"] = *content.mime_type;

                    if (std::holds_alternative<std::string>(content.data))
                    {
                        content_json["text"] = std::get<std::string>(content.data);
                    }
                    else
                    {
                        const auto& binary = std::get<std::vector<uint8_t>>(content.data);
                        static const char* b64_chars =
                            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                        std::string b64;
                        b64.reserve((binary.size() + 2) / 3 * 4);
                        for (size_t i = 0; i < binary.size(); i += 3)
                        {
                            uint32_t n = binary[i] << 16;
                            if (i + 1 < binary.size())
                                n |= binary[i + 1] << 8;
                            if (i + 2 < binary.size())
                                n |= binary[i + 2];
                            b64.push_back(b64_chars[(n >> 18) & 0x3F]);
                            b64.push_back(b64_chars[(n >> 12) & 0x3F]);
                            b64.push_back((i + 1 < binary.size()) ? b64_chars[(n >> 6) & 0x3F]
                                                                  : '=');
                            b64.push_back((i + 2 < binary.size()) ? b64_chars[n & 0x3F] : '=');
                        }
                        content_json["blob"] = b64;
                    }
                    attach_resource_content_meta_ui(content_json, app, uri);

                    fastmcpp::Json result_payload = {{"contents", {content_json}}};
                    apply_read_cache_hint(result_payload, content);
                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"}, {"id", id}, {"result", result_payload}};
                }
                catch (const NotFoundError& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return resource_not_found(id, uri);
                }
                catch (const fastmcpp::ValidationError& e)
                {
                    // An unconvertible argument is a client error.
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_error(id, kJsonRpcInvalidParams, e.what());
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_error(id, kJsonRpcInternalError, e.what());
                }
            }

            // Prompts
            if (method == "prompts/list")
            {
                fastmcpp::Json prompts_array = fastmcpp::Json::array();
                for (const auto& prompt : app.list_prompt_components())
                    prompts_array.push_back(prompt_listing_entry(prompt));
                return fastmcpp::Json{{"jsonrpc", "2.0"},
                                      {"id", id},
                                      {"result", apply_pagination(prompts_array, "prompts", params,
                                                                  app.list_page_size())}};
            }

            if (method == "prompts/get")
            {
                std::string prompt_name = params.value("name", "");
                if (prompt_name.empty())
                    return jsonrpc_error(id, kJsonRpcInvalidParams, "Missing prompt name");
                auto span = telemetry::server_span(
                    "prompt " + prompt_name, "prompts/get", app.name(), "prompt", prompt_name,
                    extract_request_meta(params),
                    session_id.empty() ? std::nullopt : std::optional<std::string>(session_id));
                try
                {
                    fastmcpp::Json args = params.value("arguments", fastmcpp::Json::object());
                    auto prompt_result = app.get_prompt_result(
                        prompt_name, args, util::versions::component_pin(params));

                    fastmcpp::Json messages_array = fastmcpp::Json::array();
                    for (const auto& msg : prompt_result.messages)
                    {
                        messages_array.push_back(
                            {{"role", msg.role}, {"content", msg.wire_content()}});
                    }

                    return fastmcpp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", [&]()
                         {
                             fastmcpp::Json result = {{"messages", messages_array}};
                             if (prompt_result.description)
                                 result["description"] = *prompt_result.description;
                             if (prompt_result.meta)
                                 result["_meta"] = *prompt_result.meta;
                             return result;
                         }()}};
                }
                catch (const NotFoundError& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return prompt_not_found(id, prompt_name, e);
                }
                catch (const fastmcpp::ValidationError& e)
                {
                    // An unconvertible argument is a client error.
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_error(id, kJsonRpcInvalidParams, e.what());
                }
                catch (const std::exception& e)
                {
                    if (span.active())
                        span.span().record_exception(e.what());
                    return jsonrpc_error(id, kJsonRpcInternalError, e.what());
                }
            }

            if (auto served = dispatch_extension_method(app, id, method, params))
                return *served;

            return jsonrpc_error(id, kJsonRpcMethodNotFound,
                                 std::string("Method '") + method + "' not found");
        }
        catch (const fastmcpp::McpError& e)
        {
            return mcp_error_response(message.value("id", fastmcpp::Json()), e);
        }
        catch (const std::exception& e)
        {
            return jsonrpc_error(message.value("id", fastmcpp::Json()), kJsonRpcInternalError,
                                 e.what());
        }
    };
    auto scope_accessor = session_accessor;
    return with_request_scope(
        app, std::move(scope_accessor),
        with_param_header_check(
            [&app] { return app.list_all_tools_info(); },
            with_prefab_rebinding(
                app, with_middleware(app, std::move(core), std::move(session_accessor)))));
}

std::function<fastmcpp::Json(const fastmcpp::Json&)>
make_mcp_handler_with_sampling(const FastMCP& app, server::SseServerWrapper& sse_server)
{
    return make_mcp_handler_with_sampling(app, [&sse_server](const std::string& session_id)
                                          { return sse_server.get_session(session_id); });
}

} // namespace fastmcpp::mcp
