#pragma once
/// @file server/request_scope.hpp
/// @brief Facts about the request this thread is serving, for code the
///        handler calls (tools, transforms, Context) without passing them down.

#include "fastmcpp/types.hpp"

#include <memory>
#include <optional>
#include <string>

namespace fastmcpp
{
class FastMCP;
}

namespace fastmcpp::server
{

class ServerSession;

struct RequestScope
{
    const FastMCP* server{nullptr};
    std::shared_ptr<ServerSession> session;
    /// The JSON-RPC id, as a string.
    std::optional<std::string> request_id;
    std::optional<std::string> session_id;
    /// The request's `_meta`, when it carried one.
    std::optional<Json> meta;
    /// The negotiated or enveloped protocol version, when known.
    std::optional<std::string> protocol_version;
    bool modern{false};
    /// "stdio", "sse", "streamable-http" or "http", when the transport said.
    std::optional<std::string> transport;
    /// Set while a background task runs this code.
    std::optional<std::string> task_id;
    /// The exposed name and requested version of a pinned tools/call.
    std::optional<std::pair<std::string, std::string>> tool_pin;
};

/// Installs @p scope for this thread, restoring the previous one when
/// destroyed.
class RequestScopeGuard
{
  public:
    explicit RequestScopeGuard(std::shared_ptr<const RequestScope> scope);
    ~RequestScopeGuard();
    RequestScopeGuard(const RequestScopeGuard&) = delete;
    RequestScopeGuard& operator=(const RequestScopeGuard&) = delete;

  private:
    std::shared_ptr<const RequestScope> previous_;
};

/// The request this thread is serving, or nullptr.
std::shared_ptr<const RequestScope> current_request_scope();

/// The key that follows one client across requests: the session id on the
/// handshake era; on the 2026-07-28 era the authenticated user. On stdio,
/// which serves one client, "process" when neither applies. nullopt when
/// nothing identifies the client (an unauthenticated 2026-07-28 HTTP request,
/// or a request without a session).
std::optional<std::string> session_scope_key(const RequestScope& scope);

} // namespace fastmcpp::server
