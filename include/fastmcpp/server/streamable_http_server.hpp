#pragma once
#include "fastmcpp/custom_route.hpp"
#include "fastmcpp/mcp/request_state.hpp"
#include "fastmcpp/server/auth.hpp"
#include "fastmcpp/server/auth_context.hpp"
#include "fastmcpp/server/event_store.hpp"
#include "fastmcpp/server/host_origin_guard.hpp"
#include "fastmcpp/server/http_socket.hpp"
#include "fastmcpp/server/session.hpp"
#include "fastmcpp/types.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <httplib.h>
#include <memory>
#include <mutex>
#include <optional>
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

class ServerStream;

/**
 * Streamable HTTP MCP server wrapper.
 *
 * This transport implements the Streamable HTTP protocol for MCP communication
 * per MCP spec version 2025-03-26:
 * - Single POST endpoint (default: /mcp)
 * - Session ID management via Mcp-Session-Id header
 * - Responses can be JSON or SSE stream
 *
 * This is a simpler transport than SSE with a single endpoint.
 * Clients send JSON-RPC requests via POST and receive responses in the
 * same HTTP response (either as JSON or SSE stream for long-running operations).
 *
 * Usage:
 *   auto handler = fastmcpp::mcp::make_mcp_handler("myserver", "1.0.0", tools);
 *   StreamableHttpServerWrapper server(handler);
 *   server.start();  // Non-blocking - runs in background thread
 *   // ... server runs ...
 *   server.stop();   // Graceful shutdown
 *
 * Reference: https://spec.modelcontextprotocol.io/specification/2025-03-26/basic/transports/
 */
class StreamableHttpServerWrapper
{
  public:
    using McpHandler = std::function<fastmcpp::Json(const fastmcpp::Json&)>;

    /**
     * Construct a Streamable HTTP server with an MCP handler.
     *
     * @param handler Function that processes JSON-RPC requests and returns responses
     * @param host Host address to bind to (default: "127.0.0.1")
     * @param port Port to listen on (default: 18080)
     *             To bind to any random available port provided by the OS use port number 0.
     * @param mcp_path Path for the MCP POST endpoint (default: "/mcp")
     * @param auth_token Optional auth token for Bearer authentication (empty = no auth required)
     * @param cors_origin Optional CORS origin (shorthand for Access-Control-Allow-Origin header)
     * @param response_headers Additional HTTP headers added to responses
     */
    explicit StreamableHttpServerWrapper(
        McpHandler handler, std::string host = "127.0.0.1", int port = 18080,
        std::string mcp_path = "/mcp", std::string auth_token = "", std::string cors_origin = "",
        std::unordered_map<std::string, std::string> response_headers = {});

    ~StreamableHttpServerWrapper();

    /**
     * Start the server in background (non-blocking).
     *
     * Launches a background thread that runs the HTTP server.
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

    /// Protect multi-round-trip `requestState` with this policy instead of a
    /// per-process key. Replicas behind one endpoint must share it, e.g.
    /// `mcp::RequestStateSecurity::from_keys({secret})`. Call before start().
    void set_request_state_security(std::shared_ptr<const mcp::RequestStateSecurity> security)
    {
        request_state_security_ = std::move(security);
    }

    /// Protect the MCP endpoint with @p provider: every GET, POST and DELETE
    /// needs a bearer token it accepts (see auth::RequireAuth for the 401/403
    /// answers), and the provider's routes (protected resource metadata, OAuth
    /// endpoints) are served alongside. The accepted AccessToken is the
    /// request's principal, and a session answers only the principal that
    /// created it. Combines with a static auth_token if both are set. Call
    /// before start().
    void set_auth(std::shared_ptr<auth::AuthProvider> provider)
    {
        auth_ = std::move(provider);
    }
    const std::shared_ptr<auth::AuthProvider>& auth() const
    {
        return auth_;
    }

    /// set_auth() with a provider over @p verifier.
    void set_token_verifier(TokenVerifier verifier)
    {
        set_auth(verifier ? std::make_shared<auth::FunctionTokenVerifier>(std::move(verifier))
                          : nullptr);
    }

    /// HTTP worker threads (default 64). Every open `subscriptions/listen`
    /// stream holds one for its lifetime; a quarter (at least 4) stay reserved
    /// for other requests, and listens past the rest are refused with
    /// INTERNAL_ERROR "Subscription limit reached". Call before start().
    void set_worker_threads(size_t count)
    {
        worker_threads_ = count == 0 ? 1 : count;
    }

    /// Interval of the `: ping` keepalive comment on idle listen streams
    /// (default 15 s).
    void set_listen_ping_interval(std::chrono::milliseconds interval)
    {
        listen_ping_interval_ = interval;
    }

    /// Gracefully end every open listen stream this server is serving (each
    /// sends its closing result), waiting up to @p wait for them to finish.
    /// stop() does this first.
    void close_listen_streams(std::chrono::milliseconds wait = std::chrono::seconds(2));

    /// Make response streams resumable: each request's SSE stream starts with
    /// a priming event and carries event ids, messages are kept in @p store
    /// (scoped to the session), and a client that reconnects with `GET` and
    /// `Last-Event-ID` gets what followed. @p retry_interval_ms is the
    /// reconnection delay suggested in priming events. Context::close_sse_stream()
    /// works only with a store set. Clients before protocol 2025-11-25 get event
    /// ids but no priming event. Call before start().
    void set_event_store(std::shared_ptr<EventStoreBase> store,
                         std::optional<int> retry_interval_ms = std::nullopt)
    {
        event_store_ = std::move(store);
        retry_interval_ms_ = retry_interval_ms;
    }
    const std::shared_ptr<EventStoreBase>& event_store() const
    {
        return event_store_;
    }

    /// Serve @p routes (e.g. `app.all_custom_routes()`) next to the MCP
    /// endpoint. A route whose path contains a regex group matches by regex.
    /// The routes handle their own authentication. Call before start().
    void set_custom_routes(std::vector<fastmcpp::CustomRoute> routes);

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
     * Get the MCP endpoint path.
     */
    const std::string& mcp_path() const
    {
        return mcp_path_;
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
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(session_id);
        if (it == sessions_.end())
            return nullptr;
        return it->second;
    }

    /**
     * Get the number of active sessions.
     */
    size_t session_count() const
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        return sessions_.size();
    }

  private:
    /// Serve one POST on the sessionless 2026-07-28 era: no Mcp-Session-Id,
    /// envelope ladder, table-mapped HTTP status.
    void handle_modern_post(const httplib::Request& req, httplib::Response& res);
    /// Answer a `subscriptions/listen` request with its SSE stream.
    void serve_listen_stream(std::shared_ptr<ServerStream> stream, const httplib::Request& req,
                             httplib::Response& res);
    struct ResumableStream;
    /// Answer a handshake-era request over a resumable stream.
    void serve_resumable_post(const httplib::Request& req, httplib::Response& res,
                              const Json& message, const std::string& session_id,
                              const std::optional<std::string>& negotiated);
    /// Answer `GET` with `Last-Event-ID`: replay, then follow a live stream.
    void serve_resumption(const httplib::Request& req, httplib::Response& res);
    struct ResumableRegistry;
    /// Listen streams this server serves at once before refusing more.
    size_t max_listen_streams() const;
    std::string generate_session_id();
    bool start_impl(const std::vector<HttpSocket>* sockets);
    void configure(httplib::Server& server, const std::string& host,
                   const auth::HttpAuth& prepared);
    bool check_auth(const std::string& auth_header) const;
    void apply_additional_response_headers(httplib::Response& res) const;

    McpHandler handler_;
    std::shared_ptr<detail::RunningCalls> running_calls_;
    std::shared_ptr<const mcp::RequestStateSecurity> request_state_security_;
    std::string host_;
    std::string bound_host_;
    std::size_t max_request_body_size_{4 * 1024 * 1024};
    HostOriginGuardOptions host_origin_guard_options_{default_host_origin_guard_options()};
    int requested_port_;
    std::atomic<int> bound_port_ = 0;
    std::string mcp_path_;
    std::string auth_token_; // Optional Bearer token for authentication
    std::shared_ptr<auth::AuthProvider> auth_;
    std::shared_ptr<auth::RequireAuth> auth_gate_;
    std::unordered_map<std::string, std::string> response_headers_;

    std::unique_ptr<detail::HttpListeners> listeners_;
    std::atomic<bool> running_{false};

    // Security limits
    static constexpr size_t MAX_SESSIONS = 1000;

    // Active sessions mapped by session ID
    std::unordered_map<std::string, std::shared_ptr<ServerSession>> sessions_;
    /// The principal that created each session (nullopt = unauthenticated).
    std::unordered_map<std::string, std::optional<std::string>> session_owners_;
    mutable std::mutex sessions_mutex_;

    std::vector<fastmcpp::CustomRoute> custom_routes_;
    std::shared_ptr<EventStoreBase> event_store_;
    std::optional<int> retry_interval_ms_;
    std::shared_ptr<ResumableRegistry> resumable_;

    size_t worker_threads_{64};
    std::chrono::milliseconds listen_ping_interval_{15000};
    std::mutex listen_mutex_;
    std::condition_variable listen_cv_;
    std::vector<std::weak_ptr<ServerStream>> listen_streams_;
    size_t listen_active_{0};
};

} // namespace fastmcpp::server
