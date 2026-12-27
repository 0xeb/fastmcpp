#pragma once
#include "fastmcpp/server/auth.hpp"
#include "fastmcpp/server/host_origin_guard.hpp"
#include "fastmcpp/server/http_socket.hpp"
#include "fastmcpp/server/server.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace httplib
{
class Server;
class Response;
} // namespace httplib

namespace fastmcpp
{
struct CustomRoute;
}

namespace fastmcpp::server
{

class HttpServerWrapper
{
  public:
    /**
     * Construct an HTTP server with a core Server instance.
     *
     * @param core Shared pointer to the core Server (routes handler)
     * @param host Host address to bind to (default: "127.0.0.1" for localhost)
     * @param port Port to listen on (default: 18080)
     *             To bind to any random available port provided by the OS use port number 0.
     * @param auth_token Optional auth token for Bearer authentication (empty = no auth required)
     * @param cors_origin Optional CORS origin (shorthand for Access-Control-Allow-Origin header)
     * @param response_headers Additional HTTP headers added to responses
     */
    HttpServerWrapper(std::shared_ptr<Server> core, std::string host = "127.0.0.1",
                      int port = 18080, std::string auth_token = "", std::string cors_origin = "",
                      std::unordered_map<std::string, std::string> response_headers = {});
    ~HttpServerWrapper();

    /// Register a custom HTTP route (e.g. `/health`) handled before the
    /// catch-all JSON-RPC POST. Must be called before start(); routes
    /// registered after start() take effect on the next start() call.
    void set_custom_routes(std::vector<fastmcpp::CustomRoute> routes);

    /// Enable the Host/Origin request guard (DNS-rebinding protection).
    /// Call before starting. The default comes from the HTTP guard settings.
    void set_host_origin_guard(HostOriginGuardOptions options)
    {
        host_origin_guard_options_ = std::move(options);
    }

    /// Set before starting the server. Applies to all routes, including OAuth.
    void set_max_request_body_size(std::size_t bytes)
    {
        max_request_body_size_ = bytes;
    }

    /// Require a bearer token @p provider accepts on every route (custom
    /// routes included), serving the provider's own routes unauthenticated.
    /// @p mcp_path names the protected resource in metadata. Call before start().
    void set_auth(std::shared_ptr<auth::AuthProvider> provider, std::string mcp_path = "/")
    {
        auth_ = std::move(provider);
        auth_path_ = std::move(mcp_path);
    }

    bool start();

    /// Serve one or more already-listening IPv4/IPv6 TCP sockets. Supply
    /// distinct, blocking handles. Success transfers ownership of all
    /// handles to this wrapper, which closes them on stop() or destruction.
    /// On failure the caller retains all handles. host() and port() describe
    /// the first socket.
    /// Each listener's Host/Origin guard uses its own bound address.
    bool start_on_sockets(const std::vector<HttpSocket>& sockets);
    void stop();
    bool running() const
    {
        return running_.load();
    }

    /**
     * Get the port the server is bound to.
     *
     * Returns 0 before the server is bound. After start(), returns the actual port
     * (useful when constructed with port 0 for OS-assigned ephemeral ports).
     */
    int port() const
    {
        return bound_port_.load();
    }

    const std::string& host() const
    {
        return bound_host_.empty() ? host_ : bound_host_;
    }

  private:
    bool start_impl(const std::vector<HttpSocket>* sockets);
    void configure(httplib::Server& server, const std::string& host,
                   const auth::HttpAuth& prepared);
    bool check_auth(const std::string& auth_header) const;
    void apply_additional_response_headers(httplib::Response& res) const;

    std::shared_ptr<Server> core_;
    std::string host_;
    std::string bound_host_;
    std::size_t max_request_body_size_{4 * 1024 * 1024};
    HostOriginGuardOptions host_origin_guard_options_{default_host_origin_guard_options()};
    int requested_port_;
    std::atomic<int> bound_port_ = 0;
    std::string auth_token_; // Optional Bearer token for authentication
    std::unordered_map<std::string, std::string> response_headers_;
    std::vector<fastmcpp::CustomRoute> custom_routes_;
    std::shared_ptr<auth::AuthProvider> auth_;
    std::string auth_path_{"/"};
    std::shared_ptr<auth::RequireAuth> auth_gate_;
    std::unique_ptr<detail::HttpListeners> listeners_;
    std::atomic<bool> running_{false};
};

} // namespace fastmcpp::server
