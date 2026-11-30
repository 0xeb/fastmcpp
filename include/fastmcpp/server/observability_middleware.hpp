#pragma once
/// @file observability_middleware.hpp
/// @brief Structured and key=value request logging, per-operation timing,
///        retries with backoff, sliding-window rate limiting, and per-user
///        usage metrics.

#include "fastmcpp/server/middleware_pipeline.hpp"

#include <chrono>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace fastmcpp::server
{

/// Receives one log record: a Python logging level (10 debug, 20 info,
/// 30 warning, 40 error, 50 critical), the logger name and the message.
using LogSink =
    std::function<void(int level, const std::string& logger, const std::string& message)>;

/// Writes "LEVEL:logger:message" to stderr, as Python's last-resort handler.
LogSink stderr_log_sink();

/// Logs every message (or those in `methods`) before and after it is
/// handled: `event`, `method`, `source`, optional payload details, then
/// `duration_ms` and, on failure, `error`. A response carrying a JSON-RPC
/// `error` counts as a failure. `structured` formats each record as a JSON
/// object, otherwise as `key=value` pairs.
class BaseLoggingMiddleware : public Middleware
{
  public:
    struct Options
    {
        LogSink sink;            ///< default: stderr_log_sink()
        std::string logger_name; ///< default: fastmcp.middleware.logging / .structured_logging
        int log_level = 20;
        bool include_payloads = false;
        bool include_payload_length = false;
        /// Adds `payload_tokens`, the payload length divided by 4.
        bool estimate_payload_tokens = false;
        /// Longer payloads are cut and end in "...". Unset: never cut.
        std::optional<std::size_t> max_payload_length = 1000;
        std::optional<std::vector<std::string>> methods;
        /// Converts the payload to text; default: compact JSON. A throwing
        /// serializer logs a warning and falls back to the default.
        std::function<std::string(const Json&)> payload_serializer;
        bool structured = false;
    };

    explicit BaseLoggingMiddleware(Options options);

    Json operator()(const MiddlewareContext& ctx, CallNext call_next) override;

  protected:
    Options options_;

  private:
    std::string serialize_payload(const MiddlewareContext& ctx) const;
    void log(const std::vector<std::pair<std::string, Json>>& fields, int level) const;
};

/// JSON log records for log aggregation: BaseLoggingMiddleware with
/// `structured` set, no payload cut, and logger
/// `fastmcp.middleware.structured_logging`.
class StructuredLoggingMiddleware : public BaseLoggingMiddleware
{
  public:
    struct Options
    {
        LogSink sink;
        int log_level = 20;
        bool include_payloads = false;
        bool include_payload_length = false;
        bool estimate_payload_tokens = false;
        std::optional<std::vector<std::string>> methods;
        std::function<std::string(const Json&)> payload_serializer;
    };

    StructuredLoggingMiddleware() : StructuredLoggingMiddleware(Options{}) {}
    explicit StructuredLoggingMiddleware(Options options);
};

/// Logs how long each tool call, resource read, prompt and listing takes:
/// "Tool 'add' completed in 1.23ms", "List tools failed after 0.40ms: <error>".
class DetailedTimingMiddleware : public Middleware
{
  public:
    explicit DetailedTimingMiddleware(LogSink sink = nullptr, int log_level = 20,
                                      std::string logger_name = "fastmcp.timing.detailed");

    Json operator()(const MiddlewareContext& ctx, CallNext call_next) override;

  private:
    LogSink sink_;
    int log_level_;
    std::string logger_name_;
};

/// Retries requests that fail with a transient error, waiting
/// `base_delay * backoff_multiplier^attempt` (at most `max_delay`) between
/// attempts. By default TransportError and ToolTimeoutError are transient,
/// as is any exception whose immediate nested cause is one.
class RetryMiddleware : public Middleware
{
  public:
    struct Options
    {
        int max_retries = 3;
        std::chrono::duration<double> base_delay{1.0};
        std::chrono::duration<double> max_delay{60.0};
        double backoff_multiplier = 2.0;
        /// Whether an error is transient; default: TransportError or ToolTimeoutError.
        std::function<bool(const std::exception&)> retry_on;
        LogSink sink;
        std::string logger_name = "fastmcp.retry";
        /// Waits between attempts; default: std::this_thread::sleep_for.
        std::function<void(std::chrono::duration<double>)> sleep;
    };

    RetryMiddleware() : RetryMiddleware(Options{}) {}
    explicit RetryMiddleware(Options options);

    /// Delay before the retry following attempt @p attempt (0-based).
    std::chrono::duration<double> delay_for(int attempt) const;
    bool should_retry(const std::exception& error) const;

    Json operator()(const MiddlewareContext& ctx, CallNext call_next) override;

  private:
    Options options_;
};

/// At most `max_requests` requests per `window_minutes` sliding window,
/// globally or per client id. A refused request fails with McpError -32000
/// "Rate limit exceeded: N requests per M minutes for client: <id>".
class SlidingWindowRateLimitingMiddleware : public Middleware
{
  public:
    using ClientIdFn = std::function<std::string(const MiddlewareContext&)>;

    explicit SlidingWindowRateLimitingMiddleware(int max_requests, int window_minutes = 1,
                                                 ClientIdFn get_client_id = nullptr);

    /// Clients currently holding request history.
    std::size_t tracked_clients() const;

    Json operator()(const MiddlewareContext& ctx, CallNext call_next) override;

  private:
    bool allow(const std::string& client);

    int max_requests_;
    int window_seconds_;
    ClientIdFn get_client_id_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::deque<std::chrono::steady_clock::time_point>> windows_;
};

/// One data point UsageMiddleware records.
struct UsageRecord
{
    std::string metric;                            ///< mcp.server.operation.duration
    double seconds = 0.0;                          ///< request duration
    std::map<std::string, std::string> attributes; ///< see UsageMiddleware
};

/// Records each `tools/call` and `prompts/get` on the
/// `mcp.server.operation.duration` histogram (seconds) of the MCP semantic
/// conventions. Attributes: `mcp.method.name`, `gen_ai.tool.name` or
/// `gen_ai.prompt.name` (left off for routing and access failures),
/// `gen_ai.operation.name` (`execute_tool`), `error.type` on failure
/// (`tool_error`, a JSON-RPC code), `rpc.status_code` for a JSON-RPC error,
/// `mcp.protocol.version`, `network.*`, `fastmcp.server.name`, and the
/// authenticated user as `enduser.pseudo.id` (keyed SHA-256, default) or
/// `enduser.id`. Nothing is recorded without a recorder: wire it to your
/// metrics exporter. Add it first so the duration covers the whole chain.
class UsageMiddleware : public Middleware
{
  public:
    using Recorder = std::function<void(const UsageRecord&)>;

    struct Options
    {
        /// "hashed" (default), "raw" or "omit".
        std::string user_id = "hashed";
        /// Key for the "hashed" digest; required for "hashed".
        std::optional<std::string> user_id_salt;
        Recorder recorder;
    };

    static constexpr const char* kOperationDurationMetric = "mcp.server.operation.duration";
    /// Bucket boundaries the conventions recommend for the metric.
    static const std::vector<double>& operation_duration_buckets();

    explicit UsageMiddleware(Options options);

    Json operator()(const MiddlewareContext& ctx, CallNext call_next) override;

  private:
    Json record(const MiddlewareContext& ctx, CallNext& call_next, const std::string& method,
                const std::string& name_attribute, const std::string& name);
    std::map<std::string, std::string> user_attributes() const;

    Options options_;
};

} // namespace fastmcpp::server
