#pragma once
/// @file contrib/component_manager.hpp
/// @brief HTTP routes that enable and disable a server's components at runtime.

#include <optional>
#include <string>
#include <vector>

namespace fastmcpp
{
class FastMCP;
}

namespace fastmcpp::contrib
{

/// Add these routes to @p server (under @p path, default "/"):
///
///     POST /tools/{name}/enable[?version=v1]
///     POST /tools/{name}/disable[?version=v1]
///     POST /resources/{uri}/enable[?version=v1]   (a URI with `{` names a template)
///     POST /resources/{uri}/disable[?version=v1]
///     POST /prompts/{name}/enable[?version=v1]
///     POST /prompts/{name}/disable[?version=v1]
///
/// Each answers `{"message": "Enabled tool: <name>"}` (or Disabled / resource /
/// prompt) after calling server.enable()/disable() for every client.
///
/// The routes take the server's authentication: with an auth provider set, a
/// request needs a token it accepts carrying its required scopes plus
/// @p required_scopes. Without one they are open, unless @p required_scopes is
/// given, in which case every request is refused with 401.
void set_up_component_manager(
    FastMCP& server, const std::string& path = "/",
    std::optional<std::vector<std::string>> required_scopes = std::nullopt);

} // namespace fastmcpp::contrib
