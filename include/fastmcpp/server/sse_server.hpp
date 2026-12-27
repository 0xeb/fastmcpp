#pragma once
#include "fastmcpp/server/auth.hpp"
#include "fastmcpp/server/host_origin_guard.hpp"
#include "fastmcpp/server/http_socket.hpp"
#include "fastmcpp/server/session.hpp"
#include "fastmcpp/types.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <httplib.h>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fastmcpp::server
{
namespace detail
{
class RunningCalls;
}

/**
 * SSE (Server-Sent Events) MCP server wrapper.
 *
 * This transport implements the SSE protocol for MCP communication:
 * - GET endpoint: Establishes SSE connection, streams JSON-RPC responses to client
 * - POST endpoint: Receives JSON-RPC requests from client
 *
 * SSE is a one-way streaming protocol where the server pushes events to the client.
 * Clients send requests via POST to the message endpoint, and receive responses
 * via the SSE stream.
 *
 * Usage:
 *   auto handler = fastmcpp::mcp::make_mcp_handler("myserver", "1.0.0", tools);
 *   SseServerWrapper server(handler);
 *   server.start();  // Non-blocking - runs in background thread
 *   // ... server runs ...
 *   server.stop();   // Graceful shutdown
 *
 * The handler should accept a JSON-RPC request (nlohmann::json) and return
 * a JSON-RPC response (nlohmann::json). The make_mcp_handler() factory
 * functions in fastmcpp/mcp/handler.hpp produce compatible handlers.
 */
class SseServerWrapper
{
  public:
    using McpHandler = std::function<fastmcpp::Json(const fastmcpp::Json&)>;

    /**
     * Construct an SSE server with an MCP handler.
     *
     * @param handler Function that processes JSON-RPC requests and returns responses
     * @param host Host address to bind to (default: "127.0.0.1")
     * @param port Port to listen on (default: 18080)
     *             To bind to any random available port provided by the OS use port number 0.
     * @param sse_path Path for SSE GET endpoint (default: "/sse")
     * @param message_path Path for POST message endpoint (default: "/messages")
     * @param auth_token Optional auth token for Bearer authentication (empty = no auth required)
     * @param cors_origin Optional CORS origin (shorthand for Access-Control-Allow-Origin header)
     * @param response_headers Additional HTTP headers added to responses
     */
    explicit SseServerWrapper(McpHandler handler, std::string host = "127.0.0.1", int port = 18080,
                              std::string sse_path = "/sse", std::string message_path = "/messages",
                              std::string auth_token = "", std::string cors_origin = "",
                              std::unordered_map<std::string, std::string> response_headers = {});

    ~SseServerWrapper();

    /**
     * Start the server in background (non-blocking).
     *
     * Launches a background thread that runs the HTTP server with SSE support.
     * Use stop() to terminate.
     *
     * @return true if server started successfully
     */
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

    /// Protect the SSE stream and the message endpoint with @p provider:
    /// both need a bearer token it accepts (see auth::RequireAuth), and the
    /// provider's routes are served alongside. A session answers only the
    /// principal that opened it. Call before start().
    void set_auth(std::shared_ptr<auth::AuthProvider> provider)
    {
        auth_ = std::move(provider);
    }
    const std::shared_ptr<auth::AuthProvider>& auth() const
    {
        return auth_;
    }

    bool start();

    /// Serve one or more already-listening IPv4/IPv6 TCP sockets. Supply
    /// distinct, blocking handles. Success transfers ownership of all
    /// handles to this wrapper, which closes them on stop() or destruction.
    /// On failure the caller retains all handles. host() and port() describe
    /// the first socket.
    /// Each listener's Host/Origin guard uses its own bound address.
    bool start_on_sockets(const std::vector<HttpSocket>& sockets);

    /**
     * Stop the server.
     *
     * Signals the server to stop and joins the background thread.
     * Safe to call multiple times.
     */
    void stop();

    /**
     * Check if server is currently running.
     */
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

    /**
     * Get the host address the server is bound to.
     */
    const std::string& host() const
    {
        return bound_host_.empty() ? host_ : bound_host_;
    }

    /**
     * Get the SSE endpoint path.
     */
    const std::string& sse_path() const
    {
        return sse_path_;
    }

    /**
     * Get the message endpoint path.
     */
    const std::string& message_path() const
    {
        return message_path_;
    }

    /**
     * Send a notification to a specific session.
     *
     * This allows server-initiated messages to be pushed to clients,
     * useful for progress updates, log messages, and other notifications
     * during long-running operations.
     *
     * @param session_id The session to send to
     * @param notification The JSON-RPC notification (should have no "id" field)
     */
    void send_notification(const std::string& session_id, const fastmcpp::Json& notification)
    {
        send_event_to_session(session_id, notification);
    }

    /**
     * Broadcast a notification to all connected sessions.
     *
     * @param notification The JSON-RPC notification to broadcast
     */
    void broadcast_notification(const fastmcpp::Json& notification)
    {
        send_event_to_all_clients(notification);
    }

    /**
     * Get the ServerSession for a given session ID.
     *
     * This allows server-initiated requests (sampling, elicitation) via
     * the session's bidirectional transport.
     *
     * @param session_id The session to get
     * @return Shared pointer to ServerSession, or nullptr if not found
     */
    std::shared_ptr<ServerSession> get_session(const std::string& session_id) const
    {
        std::lock_guard<std::mutex> lock(conns_mutex_);
        auto it = connections_.find(session_id);
        if (it == connections_.end() || !it->second->alive)
            return nullptr;
        return it->second->server_session;
    }

    /**
     * Get the number of active connections.
     */
    size_t connection_count() const
    {
        std::lock_guard<std::mutex> lock(conns_mutex_);
        return connections_.size();
    }

  private:
    void send_event_to_all_clients(const fastmcpp::Json& event);
    void send_event_to_session(const std::string& session_id, const fastmcpp::Json& event);
    std::string generate_session_id();
    bool start_impl(const std::vector<HttpSocket>* sockets);
    void configure(httplib::Server& server, const std::string& host,
                   const auth::HttpAuth& prepared);
    bool check_auth(const std::string& auth_header) const;
    void apply_additional_response_headers(httplib::Response& res) const;

    McpHandler handler_;
    std::shared_ptr<detail::RunningCalls> running_calls_;
    std::string host_;
    std::string bound_host_;
    std::size_t max_request_body_size_{4 * 1024 * 1024};
    HostOriginGuardOptions host_origin_guard_options_{default_host_origin_guard_options()};
    int requested_port_;
    std::atomic<int> bound_port_ = 0;
    std::string sse_path_;
    std::string message_path_;
    std::string auth_token_; // Optional Bearer token for authentication
    std::shared_ptr<auth::AuthProvider> auth_;
    std::shared_ptr<auth::RequireAuth> auth_gate_;
    std::unordered_map<std::string, std::string> response_headers_;

    std::unique_ptr<detail::HttpListeners> listeners_;
    std::atomic<bool> running_{false};

    // Security limits
    static constexpr size_t MAX_CONNECTIONS = 100;
    static constexpr size_t MAX_QUEUE_SIZE = 1000;

    struct ConnectionState
    {
        std::string session_id;
        std::deque<fastmcpp::Json> queue;
        std::mutex m;
        std::condition_variable cv;
        bool alive{true};
        std::shared_ptr<ServerSession> server_session; // For bidirectional requests
        std::optional<std::string> owner;              // Principal that opened the stream
        std::shared_ptr<const AccessToken> access;     // Its token, for server-side work
    };

    void handle_sse_connection(httplib::DataSink& sink, std::shared_ptr<ConnectionState> conn,
                               const std::string& session_id);

    // Active SSE connections mapped by session ID
    std::unordered_map<std::string, std::shared_ptr<ConnectionState>> connections_;
    mutable std::mutex conns_mutex_;
};

} // namespace fastmcpp::server
