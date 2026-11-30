#pragma once
/// @file contrib/bulk_tool_caller.hpp
/// @brief Tools that call several of a server's own tools in one request.

#include "fastmcpp/types.hpp"

#include <functional>
#include <mutex>
#include <set>
#include <string>

namespace fastmcpp
{
class FastMCP;
}

namespace fastmcpp::contrib
{

/// Adds `call_tools_bulk` (a list of tool + arguments) and `call_tool_bulk`
/// (one tool, a list of arguments) to a server. Each call goes through the
/// server's MCP handler, middleware included; its result comes back as
/// `{tool, arguments, content, structured_content, is_error, meta, ...}`.
/// With `continue_on_error` false the batch stops after the first error. The
/// bulk tools refuse to call themselves.
class BulkToolCaller
{
  public:
    /// Register the bulk tools on @p server, named `<prefix><separator><name>`
    /// when @p prefix is set. @p server must outlive the tools' use.
    void register_tools(FastMCP& server, const std::string& prefix = "",
                        const std::string& separator = "_");

    Json call_tools_bulk(const Json& tool_calls, bool continue_on_error = true);
    Json call_tool_bulk(const std::string& tool, const Json& tool_arguments,
                        bool continue_on_error = true);

  private:
    Json call_tool(const std::string& tool, const Json& arguments);

    FastMCP* server_ = nullptr;
    std::set<std::string> bulk_names_{"call_tools_bulk", "call_tool_bulk"};
    std::once_flag handler_once_;
    std::function<Json(const Json&)> handler_;
};

} // namespace fastmcpp::contrib
