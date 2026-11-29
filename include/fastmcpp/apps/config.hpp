#pragma once
/// @file apps/config.hpp
/// @brief MCP Apps (io.modelcontextprotocol/ui): app tool addressing, the
///        Prefab renderer resource and the `_meta.ui` rules servers apply to
///        app tools and their resources.

#include "fastmcpp/client/types.hpp"
#include "fastmcpp/resources/resource.hpp"
#include "fastmcpp/tools/tool.hpp"
#include "fastmcpp/types.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace fastmcpp::apps
{

inline constexpr const char* UI_EXTENSION_ID = "io.modelcontextprotocol/ui";
inline constexpr const char* UI_MIME_TYPE = "text/html;profile=mcp-app";

/// The resource URI a Prefab tool declares. Servers replace it on the wire
/// with the URI of a renderer resource built from the tool's settings.
inline constexpr const char* PREFAB_RENDERER_URI = "ui://prefab/renderer.html";

/// The Prefab wire protocol and renderer release the payloads target.
inline constexpr const char* PREFAB_PROTOCOL_VERSION = "0.3";
inline constexpr const char* PREFAB_RENDERER_VERSION = "0.21.1";

inline constexpr std::size_t HASH_LENGTH = 12;
inline constexpr const char* TOOL_HASH_META_KEY = "tool_hash";

// ---------------------------------------------------------------------------
// Addressing
// ---------------------------------------------------------------------------

/// The identity of tool @p tool_name in app @p app_name: the first 12 hex
/// digits of sha256(app + "\0" + tool).
std::string hash_tool(const std::string& app_name, const std::string& tool_name);

/// "__<hash>_<tool>": the name an app UI calls its own tool by, whatever the
/// tool is listed as.
std::string hashed_backend_name(const std::string& app_name, const std::string& tool_name);

/// (hash, local name) of a hashed backend name, or nullopt.
std::optional<std::pair<std::string, std::string>>
parse_hashed_backend_name(const std::string& name);

/// "ui://prefab/tool/<hash>/renderer.html".
std::string hashed_resource_uri(const std::string& app_name, const std::string& tool_name);

/// The hash in a hashed resource URI, or nullopt.
std::optional<std::string> parse_hashed_resource_uri(const std::string& uri);

/// A tool's metadata as listed: its meta with `ui` set from its AppConfig.
Json effective_meta(const tools::Tool& tool);
/// The same for a listed tool.
Json effective_meta(const client::ToolInfo& info);

/// `meta.fastmcp.tool_hash` when it is a string.
std::optional<std::string> tool_identity(const Json& meta);

/// Whether the tool has identity @p tool_hash and "app" in its visibility.
bool is_app_tool_with_identity(const Json& meta, const std::string& tool_hash);

/// Whether a component belongs on model-facing surfaces (catalogs, search
/// results). False only when `ui.visibility` is a list without "model".
bool is_model_visible(const Json& meta);
bool is_model_visible(const tools::Tool& tool);

/// Whether the tool declares the Prefab placeholder as its resource URI.
bool is_prefab_tool(const Json& meta);
bool is_prefab_tool(const tools::Tool& tool);

/// The listed tool @p name refers to: the one listed under that name, else,
/// for a hashed backend name, the first app-visible tool with its identity.
const client::ToolInfo* find_listed_tool(const std::vector<client::ToolInfo>& tools,
                                         const std::string& name);

// ---------------------------------------------------------------------------
// Renderer
// ---------------------------------------------------------------------------

/// Where the renderer loads from: the PREFAB_RENDERER_URL override (without a
/// trailing '/'), else "bundled" when PREFAB_BUNDLED_RENDERER is set, else
/// "cdn".
std::string renderer_mode();

/// The renderer's own CSP for @p mode: {"resource_domains": [...]}.
Json renderer_csp(const std::string& mode);

/// The renderer page for @p mode. "cdn" and URL modes load the renderer from
/// the CDN or the URL. "bundled" reads the self-contained page from the file
/// PREFAB_BUNDLED_RENDERER names.
/// @throws fastmcpp::Error when the bundled page cannot be read.
std::string renderer_html(const std::string& mode);

/// An app config for a tool that returns a Prefab UI: the placeholder
/// resource URI and @p config's CSP merged with the renderer's.
AppConfig prefab_app_config(AppConfig config = {});

/// The renderer resource a Prefab tool is served with.
struct RendererResource
{
    std::string uri;
    std::string mode;
    /// `{"ui": {...}}`: the CSP, permissions, domain and border preference.
    Json meta;
    AppConfig app;
};

/// The renderer resource for a tool with effective metadata @p meta.
RendererResource build_renderer_resource(const Json& meta);

/// The resource for @p renderer under @p uri.
resources::Resource renderer_resource(const RendererResource& renderer, const std::string& uri);

/// The tool identity Prefab resource URIs use: `meta.fastmcp.tool_hash`, else
/// a hash of `meta.fastmcp.app` (or "") and @p name.
std::string prefab_tool_hash(const Json& meta, const std::string& name);

/// Point a listed Prefab tool at its renderer resource, dropping the settings
/// that now live on the resource.
void rewrite_tool_meta_for_wire(client::ToolInfo& info);

// ---------------------------------------------------------------------------
// Payload tool names
// ---------------------------------------------------------------------------

/// Record, under `_meta.fastmcp.toolNames`, the identity behind every hashed
/// tool reference in a Prefab payload.
void annotate_payload_identities(Json& payload);

/// Whether @p payload carries a non-empty `_meta.fastmcp.toolNames`.
bool payload_has_identities(const Json& payload);

/// Re-address a payload's tool references: @p resolve maps an identity to
/// the name the server lists its tool under, or nullopt.
void rewrite_payload_tool_names(
    Json& payload, const std::function<std::optional<std::string>(const std::string&)>& resolve);

/// Rebind the Prefab payload in a tools/call result against @p listing, the
/// server's complete tool listing (same-named tools included).
void rebind_payload_tool_names(Json& call_result, const std::vector<client::ToolInfo>& listing);

} // namespace fastmcpp::apps
