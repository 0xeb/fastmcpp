#pragma once
/// @file mcp_config.hpp
/// @brief The canonical MCP configuration format (`{"mcpServers": {...}}`).
/// @details Each entry is a stdio server (`command`, `args`, `env`, `cwd`) or
///          a remote one (`url`, `transport`, `headers`, `auth`). Entries with
///          `tools`, `include_tags` or `exclude_tags` are "transforming":
///          connecting to one serves the backend through an in-process proxy
///          that applies those tool transforms and tag filters. Unknown
///          fields are preserved.

#include "fastmcpp/client/client.hpp"
#include "fastmcpp/tools/tool_transform.hpp"
#include "fastmcpp/types.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace fastmcpp
{
class FastMCP;
}

namespace fastmcpp::client
{
class ClientGroup;
}

namespace fastmcpp::mcp_config
{

/// "http" or "sse" from the URL path: a path segment `/sse` means SSE.
/// @throws std::invalid_argument for a URL that is not http(s).
std::string infer_transport_type_from_url(const std::string& url);

/// Fields shared by every server entry.
struct ServerCommon
{
    /// Per-request timeout in milliseconds (0 disables it).
    std::optional<int> timeout;
    std::optional<std::string> description;
    std::optional<std::string> icon;
    std::optional<Json> authentication;
    /// FastMCP transforms (a transforming entry when any is set).
    std::map<std::string, tools::ToolTransformConfig> tools;
    /// The `tools` entries as given, written back by server_to_json (fields
    /// ToolTransformConfig does not model survive the round trip). Entries in
    /// `tools` without one here are written from the parsed config.
    std::map<std::string, Json> tools_json;
    std::optional<std::set<std::string>> include_tags;
    std::optional<std::set<std::string>> exclude_tags;
    /// Fields this model does not know, kept as given.
    Json extra = Json::object();

    bool is_transforming() const
    {
        return !tools.empty() || include_tags.has_value() || exclude_tags.has_value();
    }
};

struct StdioServer : ServerCommon
{
    std::string command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;
    /// "stdio", or the alternative `type` field.
    std::string transport = "stdio";
    std::optional<std::string> type;
    std::optional<std::string> cwd;
    std::optional<bool> keep_alive;
};

struct RemoteServer : ServerCommon
{
    std::string url;
    /// "http", "streamable-http" or "sse"; inferred from the URL when unset.
    std::optional<std::string> transport;
    std::map<std::string, std::string> headers;
    /// A bearer token, or "oauth".
    std::optional<std::string> auth;
    std::optional<double> sse_read_timeout;
    std::optional<int> max_sse_event_size = 1024 * 1024;
    std::optional<std::string> type;
};

using Server = std::variant<StdioServer, RemoteServer>;

/// The common fields of either kind of entry.
const ServerCommon& common(const Server& server);

Server server_from_json(const Json& value);
Json server_to_json(const Server& server);

/// The transport that reaches @p server directly (ignoring transforms).
std::unique_ptr<client::ITransport> make_transport(const Server& server);

/// A client for @p server. A transforming entry connects through an
/// in-process proxy that applies its tool transforms and tag filters.
std::unique_ptr<client::Client> make_client(const Server& server);

/// The proxy server a transforming entry is served through (named
/// @p server_name when given).
std::unique_ptr<FastMCP> make_proxy_server(const Server& server,
                                           const std::optional<std::string>& server_name = {});

class MCPConfig
{
  public:
    std::map<std::string, Server> mcpServers;
    /// Top-level fields other than `mcpServers`, kept as given.
    Json extra = Json::object();

    void add_server(const std::string& name, Server server)
    {
        mcpServers[name] = std::move(server);
    }

    /// Parse the config. A document without `mcpServers` whose values look
    /// like server entries (`command` or `url`) is treated as the server map.
    static MCPConfig from_dict(const Json& config);
    /// All fields, unset ones omitted.
    Json to_dict() const;

    void write_to_file(const std::filesystem::path& path) const;
    /// @throws std::invalid_argument when the file is missing or empty.
    static MCPConfig from_file(const std::filesystem::path& path);
};

/// One client per configured server, plus the connection mode each entry
/// asks for with a FastMCP-specific `mode` field ("auto", "legacy" or
/// "modern"); entries without one use @p default_mode. Pass both to
/// ClientGroup::connect_all().
struct GroupFromConfig
{
    std::shared_ptr<client::ClientGroup> group;
    std::map<std::string, client::Client::ConnectMode> modes;
};
GroupFromConfig client_group_from_config(
    const MCPConfig& config,
    client::Client::ConnectMode default_mode = client::Client::ConnectMode::Auto);

/// Add or update @p server_name in the config at @p path, keeping fields the
/// file already has that @p server does not set. A missing or empty file is a
/// config with no servers.
void update_config_file(const std::filesystem::path& path, const std::string& server_name,
                        const Server& server);

} // namespace fastmcpp::mcp_config
