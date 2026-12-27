#include "fastmcpp/mcp_config.hpp"

#include "fastmcpp/app.hpp"
#include "fastmcpp/client/auth.hpp"
#include "fastmcpp/client/group.hpp"
#include "fastmcpp/client/transports.hpp"
#include "fastmcpp/mcp/dual_era.hpp"
#include "fastmcpp/mcp/handler.hpp"
#include "fastmcpp/providers/proxy_provider.hpp"
#include "fastmcpp/providers/transforms/tool_transform.hpp"
#include "fastmcpp/util/json.hpp"

#include <fstream>
#include <regex>
#include <sstream>
#include <stdexcept>

namespace fastmcpp::mcp_config
{

namespace
{
const std::set<std::string> kCommonKeys = {
    "timeout", "description", "icon", "authentication", "tools", "include_tags", "exclude_tags"};
const std::set<std::string> kStdioKeys = {"command", "args", "env",       "transport",
                                          "type",    "cwd",  "keep_alive"};
const std::set<std::string> kRemoteKeys = {
    "url", "type", "transport", "headers", "auth", "sse_read_timeout", "max_sse_event_size"};

std::optional<std::set<std::string>> tag_set(const Json& value)
{
    if (value.is_null())
        return std::nullopt;
    if (!value.is_array())
        throw std::invalid_argument("tags must be a list of strings");
    std::set<std::string> out;
    for (const auto& item : value)
        out.insert(item.get<std::string>());
    return out;
}

Json tag_json(const std::set<std::string>& tags)
{
    return Json(std::vector<std::string>(tags.begin(), tags.end()));
}

tools::ArgTransform arg_from_json(const Json& value)
{
    tools::ArgTransform arg;
    if (value.contains("name") && value["name"].is_string())
        arg.name = value["name"].get<std::string>();
    if (value.contains("description") && value["description"].is_string())
        arg.description = value["description"].get<std::string>();
    if (value.contains("default") && !value["default"].is_null())
        arg.default_value = value["default"];
    arg.hide = value.value("hide", false);
    if (value.contains("required") && value["required"].is_boolean())
        arg.required = value["required"].get<bool>();
    if (value.contains("examples") && !value["examples"].is_null())
        arg.examples = value["examples"];
    return arg;
}

Json arg_to_json(const tools::ArgTransform& arg)
{
    Json out = Json::object();
    if (arg.name)
        out["name"] = *arg.name;
    if (arg.description)
        out["description"] = *arg.description;
    if (arg.default_value)
        out["default"] = *arg.default_value;
    if (arg.hide)
        out["hide"] = true;
    if (arg.required)
        out["required"] = *arg.required;
    if (arg.examples)
        out["examples"] = *arg.examples;
    return out;
}

tools::ToolTransformConfig transform_from_json(const Json& value)
{
    if (!value.is_object())
        throw std::invalid_argument("a tool transform must be an object");
    tools::ToolTransformConfig config;
    if (value.contains("name") && value["name"].is_string())
        config.name = value["name"].get<std::string>();
    if (value.contains("description") && value["description"].is_string())
        config.description = value["description"].get<std::string>();
    if (value.contains("enabled") && value["enabled"].is_boolean())
        config.enabled = value["enabled"].get<bool>();
    if (value.contains("arguments") && value["arguments"].is_object())
        for (auto it = value["arguments"].begin(); it != value["arguments"].end(); ++it)
            config.arguments.emplace(it.key(), arg_from_json(it.value()));
    return config;
}

Json transform_to_json(const tools::ToolTransformConfig& config)
{
    Json out = Json::object();
    if (config.name)
        out["name"] = *config.name;
    if (config.description)
        out["description"] = *config.description;
    if (config.enabled)
        out["enabled"] = *config.enabled;
    Json args = Json::object();
    for (const auto& [name, arg] : config.arguments)
        args[name] = arg_to_json(arg);
    out["arguments"] = args;
    return out;
}

void read_common(ServerCommon& server, const Json& value, const std::set<std::string>& own)
{
    if (value.contains("timeout") && value["timeout"].is_number_integer())
        server.timeout = value["timeout"].get<int>();
    if (value.contains("description") && value["description"].is_string())
        server.description = value["description"].get<std::string>();
    if (value.contains("icon") && value["icon"].is_string())
        server.icon = value["icon"].get<std::string>();
    if (value.contains("authentication") && value["authentication"].is_object())
        server.authentication = value["authentication"];
    if (value.contains("tools") && value["tools"].is_object())
        for (auto it = value["tools"].begin(); it != value["tools"].end(); ++it)
        {
            server.tools.emplace(it.key(), transform_from_json(it.value()));
            server.tools_json.emplace(it.key(), it.value());
        }
    if (value.contains("include_tags"))
        server.include_tags = tag_set(value["include_tags"]);
    if (value.contains("exclude_tags"))
        server.exclude_tags = tag_set(value["exclude_tags"]);
    for (auto it = value.begin(); it != value.end(); ++it)
        if (!kCommonKeys.count(it.key()) && !own.count(it.key()))
            server.extra[it.key()] = it.value();
}

void write_common(Json& out, const ServerCommon& server)
{
    if (server.timeout)
        out["timeout"] = *server.timeout;
    if (server.description)
        out["description"] = *server.description;
    if (server.icon)
        out["icon"] = *server.icon;
    if (server.authentication)
        out["authentication"] = *server.authentication;
    if (server.is_transforming())
    {
        Json tools_json = Json::object();
        for (const auto& [name, config] : server.tools)
        {
            auto given = server.tools_json.find(name);
            tools_json[name] =
                given != server.tools_json.end() ? given->second : transform_to_json(config);
        }
        out["tools"] = tools_json;
        if (server.include_tags)
            out["include_tags"] = tag_json(*server.include_tags);
        if (server.exclude_tags)
            out["exclude_tags"] = tag_json(*server.exclude_tags);
    }
    for (auto it = server.extra.begin(); it != server.extra.end(); ++it)
        out[it.key()] = it.value();
}

bool looks_like_server(const Json& value)
{
    return value.is_object() && (value.contains("command") || value.contains("url"));
}

/// `scheme://host:port` and the path of @p url.
std::pair<std::string, std::string> split_url(const std::string& url)
{
    const auto scheme_end = url.find("://");
    const auto path_start = url.find('/', scheme_end == std::string::npos ? 0 : scheme_end + 3);
    if (path_start == std::string::npos)
        return {url, "/"};
    return {url.substr(0, path_start), url.substr(path_start)};
}
} // namespace

std::string infer_transport_type_from_url(const std::string& url)
{
    if (url.rfind("http", 0) != 0)
        throw std::invalid_argument("Invalid URL: " + url);
    const auto path = split_url(url).second;
    static const std::regex sse(R"(/sse(/|\?|&|$))");
    return std::regex_search(path, sse) ? "sse" : "http";
}

const ServerCommon& common(const Server& server)
{
    return std::visit([](const auto& s) -> const ServerCommon& { return s; }, server);
}

Server server_from_json(const Json& value)
{
    if (!value.is_object())
        throw std::invalid_argument("a server entry must be an object");
    if (value.contains("command"))
    {
        StdioServer server;
        server.command = value["command"].get<std::string>();
        if (value.contains("args") && value["args"].is_array())
            for (const auto& arg : value["args"])
                server.args.push_back(arg.is_string() ? arg.get<std::string>() : arg.dump());
        if (value.contains("env") && value["env"].is_object())
            for (auto it = value["env"].begin(); it != value["env"].end(); ++it)
                server.env[it.key()] =
                    it.value().is_string() ? it.value().get<std::string>() : it.value().dump();
        if (value.contains("transport") && value["transport"].is_string())
        {
            server.transport = value["transport"].get<std::string>();
            if (server.transport != "stdio")
                throw std::invalid_argument("a command entry must use the stdio transport");
        }
        if (value.contains("type") && value["type"].is_string())
            server.type = value["type"].get<std::string>();
        if (value.contains("cwd") && value["cwd"].is_string())
            server.cwd = value["cwd"].get<std::string>();
        if (value.contains("keep_alive") && value["keep_alive"].is_boolean())
            server.keep_alive = value["keep_alive"].get<bool>();
        read_common(server, value, kStdioKeys);
        return server;
    }
    if (value.contains("url"))
    {
        RemoteServer server;
        if (value.contains("type") && !value["type"].is_null())
            server.type = value["type"].get<std::string>();
        server.url = value["url"].get<std::string>();
        if (value.contains("transport") && value["transport"].is_string())
        {
            server.transport = value["transport"].get<std::string>();
            if (*server.transport != "http" && *server.transport != "streamable-http" &&
                *server.transport != "sse")
                throw std::invalid_argument("unknown remote transport: " + *server.transport);
        }
        if (value.contains("headers") && value["headers"].is_object())
            for (auto it = value["headers"].begin(); it != value["headers"].end(); ++it)
                server.headers[it.key()] = it.value().get<std::string>();
        if (value.contains("auth") && value["auth"].is_string())
            server.auth = value["auth"].get<std::string>();
        if (value.contains("sse_read_timeout") && value["sse_read_timeout"].is_number())
            server.sse_read_timeout = value["sse_read_timeout"].get<double>();
        if (value.contains("max_sse_event_size"))
        {
            if (value["max_sse_event_size"].is_null())
                server.max_sse_event_size.reset();
            else
                server.max_sse_event_size = value["max_sse_event_size"].get<int>();
        }
        read_common(server, value, kRemoteKeys);
        return server;
    }
    throw std::invalid_argument("a server entry needs a 'command' or a 'url'");
}

Json server_to_json(const Server& server)
{
    Json out = Json::object();
    if (const auto* stdio = std::get_if<StdioServer>(&server))
    {
        out["command"] = stdio->command;
        out["args"] = stdio->args;
        Json env = Json::object();
        for (const auto& [k, v] : stdio->env)
            env[k] = v;
        out["env"] = env;
        out["transport"] = stdio->transport;
        if (stdio->type)
            out["type"] = *stdio->type;
        if (stdio->cwd)
            out["cwd"] = *stdio->cwd;
        if (stdio->keep_alive)
            out["keep_alive"] = *stdio->keep_alive;
    }
    else
    {
        const auto& remote = std::get<RemoteServer>(server);
        out["url"] = remote.url;
        if (remote.type)
            out["type"] = *remote.type;
        if (remote.transport)
            out["transport"] = *remote.transport;
        Json headers = Json::object();
        for (const auto& [k, v] : remote.headers)
            headers[k] = v;
        out["headers"] = headers;
        if (remote.auth)
            out["auth"] = *remote.auth;
        if (remote.sse_read_timeout)
            out["sse_read_timeout"] = *remote.sse_read_timeout;
        if (remote.max_sse_event_size)
            out["max_sse_event_size"] = *remote.max_sse_event_size;
    }
    write_common(out, common(server));
    return out;
}

std::unique_ptr<client::ITransport> make_transport(const Server& server)
{
    if (const auto* stdio = std::get_if<StdioServer>(&server))
    {
        auto transport = std::make_unique<client::StdioTransport>(
            stdio->command, stdio->args, std::nullopt, stdio->keep_alive.value_or(true));
        transport->set_env(stdio->env);
        if (stdio->cwd)
            transport->set_cwd(*stdio->cwd);
        return transport;
    }
    const auto& remote = std::get<RemoteServer>(server);
    const std::string kind = remote.transport.value_or(
        remote.type == "http" || remote.type == "streamable-http" || remote.type == "sse"
            ? *remote.type
            : infer_transport_type_from_url(remote.url));
    const auto [origin, path] = split_url(remote.url);
    if (kind == "sse")
    {
        if (!remote.headers.empty() || remote.auth)
            throw std::invalid_argument(
                "headers and auth are not supported on the SSE transport; use http");
        return std::make_unique<client::SseClientTransport>(origin, path);
    }
    std::unordered_map<std::string, std::string> headers(remote.headers.begin(),
                                                         remote.headers.end());
    auto transport = std::make_unique<client::StreamableHttpTransport>(origin, path, headers);
    if (remote.auth)
    {
        if (*remote.auth == "oauth")
            transport->set_auth(std::make_shared<client::auth::OAuth>());
        else
            transport->set_auth(std::make_shared<client::auth::BearerAuth>(*remote.auth));
    }
    return transport;
}

std::unique_ptr<FastMCP> make_proxy_server(const Server& server,
                                           const std::optional<std::string>& server_name)
{
    // A fresh connection per use, as each proxied request opens its own session.
    auto factory = [server]() { return client::Client(make_transport(server)); };
    auto provider = std::make_shared<providers::ProxyProvider>(factory);
    const auto& c = common(server);
    // Tool transforms first (they may add tags), then the tag filters.
    if (!c.tools.empty())
    {
        std::unordered_map<std::string, tools::ToolTransformConfig> transforms(c.tools.begin(),
                                                                               c.tools.end());
        provider->add_transform(std::make_shared<providers::transforms::ToolTransform>(transforms));
    }
    auto app = std::make_unique<FastMCP>(server_name.value_or("FastMCP"), "1.0.0");
    app->add_provider(provider);
    if (c.include_tags)
    {
        providers::transforms::ComponentFilter filter;
        filter.tags = *c.include_tags;
        app->enable(filter, true);
    }
    if (c.exclude_tags)
    {
        providers::transforms::ComponentFilter filter;
        filter.tags = *c.exclude_tags;
        app->disable(filter);
    }
    return app;
}

std::unique_ptr<client::Client> make_client(const Server& server)
{
    if (!common(server).is_transforming())
        return std::make_unique<client::Client>(make_transport(server));
    std::shared_ptr<FastMCP> app = make_proxy_server(server);
    mcp::DualEraHandler handler(mcp::make_mcp_handler(*app));
    // The handler refers to the app; the transport keeps both alive.
    auto keep = [app, handler](const Json& message) { return handler(message); };
    return std::make_unique<client::Client>(
        std::make_unique<client::InProcessMcpTransport>(std::move(keep)));
}

MCPConfig MCPConfig::from_dict(const Json& config_in)
{
    if (!config_in.is_object())
        throw std::invalid_argument("an MCP config must be an object");
    Json config = config_in;
    if (!config.contains("mcpServers"))
    {
        bool has_servers = false;
        for (auto it = config.begin(); it != config.end(); ++it)
            has_servers = has_servers || looks_like_server(it.value());
        if (has_servers)
            config = Json{{"mcpServers", config}};
    }
    MCPConfig out;
    for (auto it = config.begin(); it != config.end(); ++it)
    {
        if (it.key() != "mcpServers")
        {
            out.extra[it.key()] = it.value();
            continue;
        }
        if (!it.value().is_object())
            throw std::invalid_argument("mcpServers must be an object");
        for (auto server = it.value().begin(); server != it.value().end(); ++server)
            out.mcpServers.emplace(server.key(), server_from_json(server.value()));
    }
    return out;
}

Json MCPConfig::to_dict() const
{
    Json servers = Json::object();
    for (const auto& [name, server] : mcpServers)
        servers[name] = server_to_json(server);
    Json out = {{"mcpServers", servers}};
    for (auto it = extra.begin(); it != extra.end(); ++it)
        out[it.key()] = it.value();
    return out;
}

void MCPConfig::write_to_file(const std::filesystem::path& path) const
{
    if (path.has_parent_path())
        std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    if (!out)
        throw std::runtime_error("cannot write " + path.string());
    out << to_dict().dump(2);
}

MCPConfig MCPConfig::from_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::string content;
    if (in)
    {
        std::ostringstream buffer;
        buffer << in.rdbuf();
        content = buffer.str();
        if (content.compare(0, 3, "\xef\xbb\xbf") == 0)
            content.erase(0, 3);
    }
    if (content.find_first_not_of(" \t\r\n") == std::string::npos)
        throw std::invalid_argument("No MCP servers defined in the config: " + path.string());
    return from_dict(util::json::parse(content));
}

GroupFromConfig client_group_from_config(const MCPConfig& config,
                                         client::Client::ConnectMode default_mode)
{
    GroupFromConfig out;
    std::map<std::string, std::shared_ptr<client::Client>> clients;
    for (const auto& [name, server] : config.mcpServers)
    {
        auto mode = default_mode;
        const auto& extra = common(server).extra;
        if (extra.contains("mode"))
        {
            if (!extra["mode"].is_string())
                throw std::invalid_argument("Protocol mode for server '" + name +
                                            "' must be a string");
            const std::string value = extra["mode"].get<std::string>();
            if (value == "auto")
                mode = client::Client::ConnectMode::Auto;
            else if (value == "legacy")
                mode = client::Client::ConnectMode::Legacy;
            else if (value == "modern")
                mode = client::Client::ConnectMode::Modern;
            else
                throw std::invalid_argument("Unknown protocol mode for server '" + name +
                                            "': " + value);
        }
        out.modes[name] = mode;
        clients[name] = std::shared_ptr<client::Client>(make_client(server));
    }
    out.group = std::make_shared<client::ClientGroup>(std::move(clients));
    return out;
}

void update_config_file(const std::filesystem::path& path, const std::string& server_name,
                        const Server& server)
{
    MCPConfig config;
    {
        std::ifstream in(path, std::ios::binary);
        std::ostringstream buffer;
        if (in)
            buffer << in.rdbuf();
        auto content = buffer.str();
        if (content.compare(0, 3, "\xef\xbb\xbf") == 0)
            content.erase(0, 3);
        if (content.find_first_not_of(" \t\r\n") != std::string::npos)
            config = MCPConfig::from_file(path);
    }
    auto existing = config.mcpServers.find(server_name);
    if (existing == config.mcpServers.end())
    {
        config.add_server(server_name, server);
    }
    else
    {
        Json merged = server_to_json(existing->second);
        Json updates = server_to_json(server);
        for (auto it = updates.begin(); it != updates.end(); ++it)
            if (it.key() == "env" && merged.contains("env") && merged["env"].is_object())
                merged["env"].update(it.value());
            else
                merged[it.key()] = it.value();
        config.add_server(server_name, server_from_json(merged));
    }
    config.write_to_file(path);
}

} // namespace fastmcpp::mcp_config
