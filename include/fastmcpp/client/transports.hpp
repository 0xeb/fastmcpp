#pragma once
#include "fastmcpp/client/client.hpp"
#include "fastmcpp/client/header_provider.hpp"
#include "fastmcpp/client/http_rpc_transport.hpp"
#include "fastmcpp/types.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fastmcpp::client
{

class ITransport;

class HttpTransport : public ITransport
{
  public:
    explicit HttpTransport(std::string base_url,
                           std::chrono::seconds timeout = std::chrono::seconds(300),
                           std::unordered_map<std::string, std::string> headers = {},
                           bool verify_ssl = true)
        : base_url_(std::move(base_url)), timeout_(timeout), headers_(std::move(headers)),
          verify_ssl_(verify_ssl)
    {
    }

    /// Install a provider consulted on every request; its entries override the
    /// static headers passed to the constructor.
    ///
    /// Set this before the first request. The provider is invoked on the
    /// calling thread and must be safe to call from any thread that issues
    /// requests through this transport.
    void set_header_provider(HeaderProvider provider)
    {
        header_provider_ = std::move(provider);
    }
    fastmcpp::Json request(const std::string& route, const fastmcpp::Json& payload);

    // Stream response to POST requests (optional, via libcurl if available)
    void request_stream_post(const std::string& route, const fastmcpp::Json& payload,
                             const std::function<void(const fastmcpp::Json&)>& on_event);

    std::chrono::seconds timeout() const
    {
        return timeout_;
    }

  private:
    std::string base_url_;
    std::chrono::seconds timeout_;
    std::unordered_map<std::string, std::string> headers_;
    HeaderProvider header_provider_;
    bool verify_ssl_{true};

    /// Static headers with any provider entries merged over them.
    std::unordered_map<std::string, std::string> effective_headers(const HeaderRequest& req) const;
};

// Launches an MCP stdio server as a subprocess and performs JSON-RPC requests
// over its stdin/stdout. By default, the subprocess is kept alive between calls;
// pass keep_alive=false to spawn per call.
class StdioTransport : public ITransport, public INotificationTransport
{
  public:
    /// Construct a StdioTransport with optional stderr logging (v2.13.0+)
    /// @param command The command to execute (e.g., "python", "node")
    /// @param args Command-line arguments
    /// @param log_file Optional path where subprocess stderr will be written.
    ///                 If provided, stderr is redirected to this file in append mode.
    ///                 If not provided, stderr is captured and included in error messages.
    /// @param keep_alive Whether to keep the subprocess alive between calls. Defaults to true.
    explicit StdioTransport(std::string command, std::vector<std::string> args = {},
                            std::optional<std::filesystem::path> log_file = std::nullopt,
                            bool keep_alive = true);

    /// Construct with ostream pointer for stderr (v2.13.0+)
    /// @param command The command to execute
    /// @param args Command-line arguments
    /// @param log_stream Stream pointer where subprocess stderr will be written
    ///                   Caller retains ownership; must remain valid during request()
    /// @param keep_alive Whether to keep the subprocess alive between calls. Defaults to true.
    StdioTransport(std::string command, std::vector<std::string> args, std::ostream* log_stream,
                   bool keep_alive = true);

    StdioTransport(const StdioTransport&) = delete;
    StdioTransport& operator=(const StdioTransport&) = delete;
    StdioTransport(StdioTransport&&) noexcept;
    StdioTransport& operator=(StdioTransport&&) noexcept;

    ~StdioTransport();

    fastmcpp::Json request(const std::string& route, const fastmcpp::Json& payload) override;

    /// Send a JSON-RPC notification: no `id`, and no reply is awaited.
    void notify(const std::string& route, const fastmcpp::Json& payload) override;

    void set_keep_alive(bool value) override
    {
        keep_alive_ = value;
    }
    bool keep_alive() const noexcept
    {
        return keep_alive_;
    }

    /// Variables added to (or overriding) the inherited environment of the
    /// subprocess. Takes effect on the next spawn.
    void set_env(std::map<std::string, std::string> env)
    {
        env_ = std::move(env);
    }
    const std::map<std::string, std::string>& env() const noexcept
    {
        return env_;
    }

    /// Working directory of the subprocess (empty = inherit).
    void set_cwd(std::string cwd)
    {
        cwd_ = std::move(cwd);
    }
    const std::string& cwd() const noexcept
    {
        return cwd_;
    }

    /// Server notifications read while waiting for a response go here.
    void set_notification_callback(std::function<void(const fastmcpp::Json&)> callback) override;

  private:
    /// Shared implementation for requests and notifications.
    /// @param expect_response false for notifications, where waiting for a reply
    ///        that will never arrive would block until the read timeout.
    fastmcpp::Json send_message(const std::string& route, const fastmcpp::Json& payload,
                                bool expect_response);

    std::string command_;
    std::vector<std::string> args_;
    std::optional<std::filesystem::path> log_file_;
    std::ostream* log_stream_ = nullptr;
    bool keep_alive_{true};
    std::map<std::string, std::string> env_;
    std::string cwd_;
    int64_t next_id_{1};
    std::function<void(const fastmcpp::Json&)> notification_callback_;

    struct State;
    std::unique_ptr<State> state_;
};

/// SSE client transport for connecting to MCP servers using Server-Sent Events protocol.
/// This transport works with SSE-based MCP servers.
///
/// The SSE protocol works as follows:
/// 1. Client connects to /sse endpoint (GET) to establish event stream
/// 2. Client sends JSON-RPC requests to /messages endpoint (POST)
/// 3. Server sends JSON-RPC responses back via the SSE stream
class SseClientTransport : public ITransport,
                           public IServerRequestTransport,
                           public IResettableTransport,
                           public ISessionTransport,
                           public INotificationTransport
{
  public:
    /// Construct an SSE client transport
    /// @param base_url The base URL of the MCP server (e.g., "http://127.0.0.1:8766")
    ///                 Will connect to {base_url}/sse and post to {base_url}/messages
    /// @param sse_path Path for SSE endpoint (default: "/sse")
    /// @param messages_path Path for message endpoint (default: "/messages")
    explicit SseClientTransport(std::string base_url, std::string sse_path = "/sse",
                                std::string messages_path = "/messages", bool verify_ssl = true);

    ~SseClientTransport();

    /// Send a JSON-RPC request and wait for response
    fastmcpp::Json request(const std::string& route, const fastmcpp::Json& payload) override;

    /// Send a JSON-RPC notification: no `id`, and no reply is awaited on the
    /// event stream.
    void notify(const std::string& route, const fastmcpp::Json& payload) override;

    /// Check if connected to SSE stream
    bool is_connected() const;

    /// Get the current MCP session ID (from the SSE "endpoint" event).
    std::string session_id() const override;

    /// Check if a session ID has been set.
    bool has_session() const override;

    void set_server_request_handler(ServerRequestHandler handler) override;

    void set_notification_callback(std::function<void(const fastmcpp::Json&)> callback) override;

    void reset(bool full = false) override;

  private:
    void start_sse_listener();
    void stop_sse_listener();
    void process_sse_event(const fastmcpp::Json& event);

    std::string base_url_;
    std::string sse_path_;
    std::string messages_path_;
    bool verify_ssl_{true};
    mutable std::mutex endpoint_mutex_;
    std::string endpoint_path_; // Endpoint path from SSE with session_id
    std::string session_id_;

    // SSE listener thread and state
    std::unique_ptr<std::thread> sse_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};

    // Request/response matching
    std::atomic<int64_t> next_id_{1};
    std::mutex pending_mutex_;
    std::condition_variable pending_cv_;
    std::unordered_map<int64_t, std::promise<fastmcpp::Json>> pending_requests_;

    std::mutex request_handler_mutex_;
    ServerRequestHandler server_request_handler_;
    std::function<void(const fastmcpp::Json&)> notification_callback_;
};

/// Streamable HTTP client transport for connecting to MCP servers using the
/// Streamable HTTP protocol (MCP spec version 2025-03-26).
///
/// This transport is simpler than SSE:
/// 1. Client sends POST requests to a single endpoint (default: /mcp)
/// 2. Server responds with JSON or SSE stream
/// 3. Session ID management via Mcp-Session-Id header
///
/// Reference: https://spec.modelcontextprotocol.io/specification/2025-03-26/basic/transports/
class StreamableHttpTransport : public HttpRpcTransport
{
  public:
    /// Construct a Streamable HTTP client transport
    /// @param base_url The base URL of the MCP server (e.g., "http://127.0.0.1:8080")
    /// @param mcp_path Path for the MCP endpoint (default: "/mcp")
    /// @param headers Additional headers to include in requests
    explicit StreamableHttpTransport(std::string base_url, std::string mcp_path = "/mcp",
                                     std::unordered_map<std::string, std::string> headers = {},
                                     bool verify_ssl = true);

    ~StreamableHttpTransport() override;
    std::unique_ptr<ITransport> new_session() const override;

    /// Clear session state so subsequent requests behave as a fresh client.
    void reset_session()
    {
        reset(true);
    }

  protected:
    HttpResponse post(const std::string& url, const std::string& path,
                      const std::unordered_map<std::string, std::string>& headers,
                      const std::string& body) override;
    HttpResponse get(const std::string& url, const std::string& path,
                     const std::unordered_map<std::string, std::string>& headers) override;
    void get_stream(const std::string& url, const std::string& path,
                    const std::unordered_map<std::string, std::string>& headers,
                    const StreamSink& sink, StreamCancel& cancel) override;

    void post_stream(const std::string& url, const std::string& path,
                     const std::unordered_map<std::string, std::string>& headers,
                     const std::string& body, const StreamSink& sink,
                     StreamCancel& cancel) override;

  private:
    void stream_request(const std::string& method, const std::string& url, const std::string& path,
                        const std::unordered_map<std::string, std::string>& headers,
                        const std::string& body, const StreamSink& sink, StreamCancel& cancel);
};

} // namespace fastmcpp::client
