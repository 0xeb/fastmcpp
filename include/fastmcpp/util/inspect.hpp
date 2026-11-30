#pragma once
/// @file inspect.hpp
/// @brief Describe a FastMCP server's components as a JSON manifest.

#include "fastmcpp/types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace fastmcpp
{
class FastMCP;
}

namespace fastmcpp::util::inspect
{

struct ToolInfo
{
    std::string key;
    std::string name;
    std::optional<std::string> description;
    Json input_schema = Json::object();
    std::optional<Json> output_schema;
    std::optional<Json> annotations;
    std::optional<std::vector<std::string>> tags;
    std::optional<std::string> title;
    std::optional<Json> icons;
    std::optional<Json> meta;
};

struct PromptInfo
{
    std::string key;
    std::string name;
    std::optional<std::string> description;
    std::optional<Json> arguments;
    std::optional<std::vector<std::string>> tags;
    std::optional<std::string> title;
    std::optional<Json> icons;
    std::optional<Json> meta;
};

struct ResourceInfo
{
    std::string key;
    std::string uri;
    std::optional<std::string> name;
    std::optional<std::string> description;
    std::optional<std::string> mime_type;
    std::optional<Json> annotations;
    std::optional<std::vector<std::string>> tags;
    std::optional<std::string> title;
    std::optional<Json> icons;
    std::optional<Json> meta;
};

struct TemplateInfo
{
    std::string key;
    std::string uri_template;
    std::optional<std::string> name;
    std::optional<std::string> description;
    std::optional<std::string> mime_type;
    std::optional<Json> parameters;
    std::optional<Json> annotations;
    std::optional<std::vector<std::string>> tags;
    std::optional<std::string> title;
    std::optional<Json> icons;
    std::optional<Json> meta;
};

struct FastMCPInfo
{
    std::string name;
    std::optional<std::string> instructions;
    std::optional<std::string> version;
    std::optional<std::string> website_url;
    std::optional<Json> icons;
    /// Version of the library producing the manifest.
    std::string fastmcp_version;
    /// Newest MCP protocol revision the library supports.
    std::string mcp_version;
    int server_generation = 2;
    std::vector<ToolInfo> tools;
    std::vector<PromptInfo> prompts;
    std::vector<ResourceInfo> resources;
    std::vector<TemplateInfo> templates;
    Json capabilities = Json::object();
};

enum class InspectFormat
{
    FastMCP,
    Mcp,
};

/// Parse "fastmcp" / "mcp"; throws std::invalid_argument otherwise.
InspectFormat parse_inspect_format(const std::string& format);

/// The visible components of @p app (visibility and enable rules applied).
FastMCPInfo inspect_fastmcp(const FastMCP& app);

/// The FastMCP manifest: server, environment, tools, prompts, resources,
/// templates, with snake_case fields.
Json fastmcp_info_to_json(const FastMCPInfo& info);
std::string format_fastmcp_info(const FastMCPInfo& info);

/// The standard MCP view (serverInfo, tools, prompts, resources,
/// resourceTemplates as a client sees them over a handshake-era session).
Json mcp_info_to_json(const FastMCP& app);
std::string format_mcp_info(const FastMCP& app);

/// Format @p app as @p format; @p info is reused for the FastMCP format.
std::string format_info(const FastMCP& app, InspectFormat format,
                        const std::optional<FastMCPInfo>& info = std::nullopt);

} // namespace fastmcpp::util::inspect
