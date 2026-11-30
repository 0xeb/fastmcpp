#include "fastmcpp/server/observability_middleware.hpp"

#include "../internal/pyjson.hpp"
#include "fastmcpp/app.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/server/auth_context.hpp"
#include "fastmcpp/telemetry.hpp"
#include "fastmcpp/util/crypto.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <set>
#include <thread>
#include <typeinfo>

namespace fastmcpp::server
{

namespace
{

using internal::pyjson::OrderedJson;
using Clock = std::chrono::steady_clock;

constexpr int kError = 40;
constexpr int kWarning = 30;

const char* level_name(int level)
{
    if (level >= 50)
        return "CRITICAL";
    if (level >= 40)
        return "ERROR";
    if (level >= 30)
        return "WARNING";
    if (level >= 20)
        return "INFO";
    return "DEBUG";
}

double round2(double value)
{
    return std::round(value * 100.0) / 100.0;
}

double elapsed_ms(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::string fixed(double value, int digits)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", digits, value);
    return buf;
}

/// The JSON-RPC error a response carries, if any.
const Json* response_error(const Json& response)
{
    if (!response.is_object())
        return nullptr;
    auto it = response.find("error");
    return it != response.end() && it->is_object() ? &*it : nullptr;
}

std::string error_message(const Json& error)
{
    auto it = error.find("message");
    return it != error.end() && it->is_string() ? it->get<std::string>() : error.dump();
}

/// The MCP request type a method's message parses as.
std::string payload_type(const MiddlewareContext& ctx)
{
    static const std::map<std::string, std::string> names = {
        {"initialize", "InitializeRequest"},
        {"ping", "PingRequest"},
        {"tools/call", "CallToolRequestParams"},
        {"tools/list", "ListToolsRequest"},
        {"resources/read", "ReadResourceRequestParams"},
        {"resources/list", "ListResourcesRequest"},
        {"resources/templates/list", "ListResourceTemplatesRequest"},
        {"prompts/get", "GetPromptRequestParams"},
        {"prompts/list", "ListPromptsRequest"},
        {"completion/complete", "CompleteRequest"},
        {"logging/setLevel", "SetLevelRequest"},
        {"server/discover", "DiscoverRequest"},
    };
    auto it = names.find(ctx.method);
    if (it != names.end())
        return it->second;
    return ctx.type == "notification" ? "JSONRPCNotification" : "JSONRPCRequest";
}

std::string exception_type_name(const std::exception& e)
{
    if (dynamic_cast<const ToolTimeoutError*>(&e))
        return "ToolTimeoutError";
    if (dynamic_cast<const TransportError*>(&e))
        return "TransportError";
    if (dynamic_cast<const McpError*>(&e))
        return "McpError";
    if (dynamic_cast<const NotFoundError*>(&e))
        return "NotFoundError";
    if (dynamic_cast<const ValidationError*>(&e))
        return "ValidationError";
    if (dynamic_cast<const AuthorizationError*>(&e))
        return "AuthorizationError";
    if (dynamic_cast<const fastmcpp::Error*>(&e))
        return "Error";
    std::string name = typeid(e).name();
    for (const char* prefix : {"class ", "struct "})
        if (name.rfind(prefix, 0) == 0)
            name.erase(0, std::char_traits<char>::length(prefix));
    return name;
}

bool is_transient(const std::exception& e)
{
    return dynamic_cast<const TransportError*>(&e) || dynamic_cast<const ToolTimeoutError*>(&e);
}

} // namespace

LogSink stderr_log_sink()
{
    return [](int level, const std::string& logger, const std::string& message)
    { std::cerr << level_name(level) << ":" << logger << ":" << message << std::endl; };
}

// --- Logging ----------------------------------------------------------------

BaseLoggingMiddleware::BaseLoggingMiddleware(Options options) : options_(std::move(options))
{
    if (!options_.sink)
        options_.sink = stderr_log_sink();
    if (options_.logger_name.empty())
        options_.logger_name = options_.structured ? "fastmcp.middleware.structured_logging"
                                                   : "fastmcp.middleware.logging";
}

namespace
{
/// What a method's middleware sees as its message: the params of a tool
/// call, resource read or prompt get, the whole request otherwise.
const Json& logged_message(const MiddlewareContext& ctx)
{
    static const Json empty = Json::object();
    if (ctx.method == "tools/call" || ctx.method == "resources/read" || ctx.method == "prompts/get")
    {
        auto it = ctx.message.find("params");
        return it != ctx.message.end() ? *it : empty;
    }
    return ctx.message;
}
} // namespace

std::string BaseLoggingMiddleware::serialize_payload(const MiddlewareContext& ctx) const
{
    const Json& message = logged_message(ctx);
    if (options_.payload_serializer)
    {
        try
        {
            return options_.payload_serializer(message);
        }
        catch (const std::exception& e)
        {
            options_.sink(kWarning, options_.logger_name,
                          "Failed to serialize payload due to " + std::string(e.what()) + ": " +
                              ctx.type + " " + ctx.method + " " + ctx.source + ".");
        }
    }
    return message.dump();
}

void BaseLoggingMiddleware::log(const std::vector<std::pair<std::string, Json>>& fields,
                                int level) const
{
    std::string text;
    if (options_.structured)
    {
        OrderedJson record = OrderedJson::object();
        for (const auto& [key, value] : fields)
            record[key] = OrderedJson::parse(value.dump());
        text = internal::pyjson::dumps(record);
    }
    else
    {
        for (const auto& [key, value] : fields)
            text += (text.empty() ? "" : " ") + key + "=" +
                    internal::pyjson::str(OrderedJson::parse(value.dump()));
    }
    options_.sink(level, options_.logger_name, text);
}

Json BaseLoggingMiddleware::operator()(const MiddlewareContext& ctx, CallNext call_next)
{
    if (options_.methods && std::find(options_.methods->begin(), options_.methods->end(),
                                      ctx.method) == options_.methods->end())
        return call_next(ctx);

    const std::string method = ctx.method.empty() ? "unknown" : ctx.method;
    std::vector<std::pair<std::string, Json>> before = {
        {"event", ctx.type + "_start"}, {"method", method}, {"source", ctx.source}};
    if (options_.include_payloads || options_.include_payload_length ||
        options_.estimate_payload_tokens)
    {
        std::string payload = serialize_payload(ctx);
        std::size_t chars = 0;
        for (unsigned char c : payload)
            chars += (c & 0xC0) != 0x80;
        if (options_.estimate_payload_tokens)
            before.emplace_back("payload_tokens", chars / 4);
        if (options_.include_payload_length)
            before.emplace_back("payload_length", chars);
        if (options_.max_payload_length && *options_.max_payload_length > 0 &&
            chars > *options_.max_payload_length)
        {
            std::size_t kept = 0, bytes = 0;
            while (bytes < payload.size() && kept < *options_.max_payload_length)
            {
                ++bytes;
                while (bytes < payload.size() &&
                       (static_cast<unsigned char>(payload[bytes]) & 0xC0) == 0x80)
                    ++bytes;
                ++kept;
            }
            payload = payload.substr(0, bytes) + "...";
        }
        if (options_.include_payloads)
        {
            before.emplace_back("payload", payload);
            before.emplace_back("payload_type", payload_type(ctx));
        }
    }
    log(before, options_.log_level);

    const auto start = Clock::now();
    auto failed = [&](const std::string& error)
    {
        log({{"event", ctx.type + "_error"},
             {"method", method},
             {"source", ctx.source},
             {"duration_ms", round2(elapsed_ms(start))},
             {"error", error}},
            kError);
    };
    Json result;
    try
    {
        result = call_next(ctx);
    }
    catch (const std::exception& e)
    {
        failed(e.what());
        throw;
    }
    if (const Json* error = response_error(result))
    {
        failed(error_message(*error));
        return result;
    }
    log({{"event", ctx.type + "_success"},
         {"method", method},
         {"source", ctx.source},
         {"duration_ms", round2(elapsed_ms(start))}},
        options_.log_level);
    return result;
}

namespace
{
BaseLoggingMiddleware::Options structured_options(StructuredLoggingMiddleware::Options o)
{
    BaseLoggingMiddleware::Options out;
    out.sink = std::move(o.sink);
    out.log_level = o.log_level;
    out.include_payloads = o.include_payloads;
    out.include_payload_length = o.include_payload_length;
    out.estimate_payload_tokens = o.estimate_payload_tokens;
    out.max_payload_length = std::nullopt;
    out.methods = std::move(o.methods);
    out.payload_serializer = std::move(o.payload_serializer);
    out.structured = true;
    return out;
}
} // namespace

StructuredLoggingMiddleware::StructuredLoggingMiddleware(Options options)
    : BaseLoggingMiddleware(structured_options(std::move(options)))
{
}

// --- Detailed timing --------------------------------------------------------

DetailedTimingMiddleware::DetailedTimingMiddleware(LogSink sink, int log_level,
                                                   std::string logger_name)
    : sink_(sink ? std::move(sink) : stderr_log_sink()), log_level_(log_level),
      logger_name_(std::move(logger_name))
{
}

Json DetailedTimingMiddleware::operator()(const MiddlewareContext& ctx, CallNext call_next)
{
    std::string operation;
    if (ctx.method == "tools/call")
        operation = "Tool '" + ctx.tool_name.value_or("unknown") + "'";
    else if (ctx.method == "resources/read")
        operation = "Resource '" + ctx.resource_uri.value_or("unknown") + "'";
    else if (ctx.method == "prompts/get")
        operation = "Prompt '" + ctx.prompt_name.value_or("unknown") + "'";
    else if (ctx.method == "tools/list")
        operation = "List tools";
    else if (ctx.method == "resources/list")
        operation = "List resources";
    else if (ctx.method == "resources/templates/list")
        operation = "List resource templates";
    else if (ctx.method == "prompts/list")
        operation = "List prompts";
    else
        return call_next(ctx);

    const auto start = Clock::now();
    auto failed = [&](const std::string& error)
    {
        sink_(log_level_, logger_name_,
              operation + " failed after " + fixed(elapsed_ms(start), 2) + "ms: " + error);
    };
    Json result;
    try
    {
        result = call_next(ctx);
    }
    catch (const std::exception& e)
    {
        failed(e.what());
        throw;
    }
    if (const Json* error = response_error(result))
        failed(error_message(*error));
    else
        sink_(log_level_, logger_name_,
              operation + " completed in " + fixed(elapsed_ms(start), 2) + "ms");
    return result;
}

// --- Retry ------------------------------------------------------------------

RetryMiddleware::RetryMiddleware(Options options) : options_(std::move(options))
{
    if (!options_.sink)
        options_.sink = stderr_log_sink();
    if (!options_.sleep)
        options_.sleep = [](std::chrono::duration<double> d) { std::this_thread::sleep_for(d); };
}

std::chrono::duration<double> RetryMiddleware::delay_for(int attempt) const
{
    const double delay =
        options_.base_delay.count() * std::pow(options_.backoff_multiplier, attempt);
    return std::chrono::duration<double>(std::min(delay, options_.max_delay.count()));
}

bool RetryMiddleware::should_retry(const std::exception& error) const
{
    auto matches = [this](const std::exception& e)
    { return options_.retry_on ? options_.retry_on(e) : is_transient(e); };
    if (matches(error))
        return true;
    if (const auto* nested = dynamic_cast<const std::nested_exception*>(&error))
    {
        try
        {
            nested->rethrow_nested();
        }
        catch (const std::exception& cause)
        {
            return matches(cause);
        }
        catch (...)
        {
        }
    }
    return false;
}

Json RetryMiddleware::operator()(const MiddlewareContext& ctx, CallNext call_next)
{
    if (ctx.type != "request")
        return call_next(ctx);
    for (int attempt = 0;; ++attempt)
    {
        try
        {
            return call_next(ctx);
        }
        catch (const std::exception& error)
        {
            if (attempt >= options_.max_retries || !should_retry(error))
                throw;
            const auto delay = delay_for(attempt);
            options_.sink(
                kWarning, options_.logger_name,
                "Request " + ctx.method + " failed (attempt " + std::to_string(attempt + 1) + "/" +
                    std::to_string(options_.max_retries + 1) + "): " + exception_type_name(error) +
                    ": " + error.what() + ". Retrying in " + fixed(delay.count(), 1) + "s...");
            options_.sleep(delay);
        }
    }
}

// --- Sliding-window rate limiting ---------------------------------------------

SlidingWindowRateLimitingMiddleware::SlidingWindowRateLimitingMiddleware(int max_requests,
                                                                         int window_minutes,
                                                                         ClientIdFn get_client_id)
    : max_requests_(max_requests), window_seconds_(window_minutes * 60),
      get_client_id_(std::move(get_client_id))
{
}

std::size_t SlidingWindowRateLimitingMiddleware::tracked_clients() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return windows_.size();
}

bool SlidingWindowRateLimitingMiddleware::allow(const std::string& client)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = Clock::now();
    const auto cutoff = now - std::chrono::seconds(window_seconds_);
    // A window whose newest request has expired holds nothing; drop it.
    for (auto it = windows_.begin(); it != windows_.end();)
        if (it->first != client && (it->second.empty() || it->second.back() < cutoff))
            it = windows_.erase(it);
        else
            ++it;
    auto& window = windows_[client];
    while (!window.empty() && window.front() < cutoff)
        window.pop_front();
    if (static_cast<int>(window.size()) < max_requests_)
    {
        window.push_back(now);
        return true;
    }
    return false;
}

Json SlidingWindowRateLimitingMiddleware::operator()(const MiddlewareContext& ctx,
                                                     CallNext call_next)
{
    if (ctx.type != "request")
        return call_next(ctx);
    const std::string client = get_client_id_ ? get_client_id_(ctx) : "global";
    if (!allow(client))
        throw McpError(-32000, "Rate limit exceeded: " + std::to_string(max_requests_) +
                                   " requests per " + std::to_string(window_seconds_ / 60) +
                                   " minutes for client: " + client);
    return call_next(ctx);
}

// --- Usage ------------------------------------------------------------------

const std::vector<double>& UsageMiddleware::operation_duration_buckets()
{
    static const std::vector<double> buckets = {0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1,
                                                2,    5,    10,   30,  60,  120, 300};
    return buckets;
}

UsageMiddleware::UsageMiddleware(Options options) : options_(std::move(options))
{
    const auto& mode = options_.user_id;
    if (mode != "hashed" && mode != "raw" && mode != "omit")
        throw std::invalid_argument("user_id must be 'hashed', 'raw', or 'omit', not '" + mode +
                                    "'");
    if (mode == "hashed" && (!options_.user_id_salt || options_.user_id_salt->empty()))
        throw std::invalid_argument(
            "UsageMiddleware hashes user IDs by default and needs a secret key to do it "
            "safely. Pass user_id_salt='<secret>', or choose user_id='raw' to record "
            "identities as-is or user_id='omit' to record no user.");
}

std::map<std::string, std::string> UsageMiddleware::user_attributes() const
{
    if (options_.user_id == "omit")
        return {};
    const AccessToken* token = current_access_token();
    if (!token)
        return {};
    const std::string identity =
        token->subject && !token->subject->empty() ? *token->subject : token->client_id;
    if (identity.empty())
        return {};
    if (options_.user_id == "raw")
        return {{"enduser.id", identity}};
    const auto& salt = *options_.user_id_salt;
    const auto digest = util::crypto::hmac_sha256(
        util::crypto::Bytes(salt.begin(), salt.end()),
        reinterpret_cast<const std::uint8_t*>(identity.data()), identity.size());
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < 16; ++i)
    {
        out.push_back(hex[digest[i] >> 4]);
        out.push_back(hex[digest[i] & 0x0F]);
    }
    return {{"enduser.pseudo.id", out}};
}

Json UsageMiddleware::operator()(const MiddlewareContext& ctx, CallNext call_next)
{
    if (ctx.method == "tools/call")
        return record(ctx, call_next, "tools/call", "gen_ai.tool.name", ctx.tool_name.value_or(""));
    if (ctx.method == "prompts/get")
        return record(ctx, call_next, "prompts/get", "gen_ai.prompt.name",
                      ctx.prompt_name.value_or(""));
    return call_next(ctx);
}

Json UsageMiddleware::record(const MiddlewareContext& ctx, CallNext& call_next,
                             const std::string& method, const std::string& name_attribute,
                             const std::string& name)
{
    static const std::set<int> kNonErrorCodes = {-32700, -32600, -32601, -32602, -32002};

    UsageRecord point;
    point.metric = kOperationDurationMetric;
    auto& attrs = point.attributes;
    attrs["mcp.method.name"] = method;
    attrs[name_attribute] = name;
    const Json params = ctx.message.value("params", Json::object());
    if (params.is_object() && params.contains("_meta") && params["_meta"].is_object())
    {
        auto version = params["_meta"].find("io.modelcontextprotocol/protocolVersion");
        if (version != params["_meta"].end() && version->is_string())
            attrs["mcp.protocol.version"] = version->get<std::string>();
    }
    if (auto transport = telemetry::current_network_transport())
    {
        attrs["network.transport"] = transport->transport;
        if (!transport->protocol_name.empty())
            attrs["network.protocol.name"] = transport->protocol_name;
        if (!transport->protocol_version.empty())
            attrs["network.protocol.version"] = transport->protocol_version;
    }
    if (ctx.server)
        attrs["fastmcp.server.name"] = ctx.server->name();
    for (auto& [key, value] : user_attributes())
        attrs[key] = value;
    if (method == "tools/call")
        attrs["gen_ai.operation.name"] = "execute_tool";

    auto rpc_error = [&](int code)
    {
        attrs["rpc.status_code"] = std::to_string(code);
        if (!kNonErrorCodes.count(code))
            attrs["error.type"] = std::to_string(code);
    };
    const auto start = Clock::now();
    auto finish = [&]
    {
        point.seconds = std::chrono::duration<double>(Clock::now() - start).count();
        if (options_.recorder)
            options_.recorder(point);
    };

    Json result;
    try
    {
        result = call_next(ctx);
    }
    catch (const std::exception& e)
    {
        if (dynamic_cast<const NotFoundError*>(&e) || dynamic_cast<const AuthorizationError*>(&e))
            attrs.erase(name_attribute);
        if (const auto* mcp = dynamic_cast<const McpError*>(&e))
            rpc_error(mcp->code());
        else if (method == "tools/call")
            attrs["error.type"] = "tool_error";
        else if (dynamic_cast<const NotFoundError*>(&e) || dynamic_cast<const ValidationError*>(&e))
            rpc_error(-32602);
        else if (dynamic_cast<const fastmcpp::Error*>(&e))
            rpc_error(-32603);
        else
            attrs["error.type"] = exception_type_name(e);
        finish();
        throw;
    }
    if (const Json* error = response_error(result))
    {
        const int code = error->value("code", -32603);
        if (method == "prompts/get" && error_message(*error).rfind("Unknown prompt", 0) == 0)
            attrs.erase(name_attribute);
        rpc_error(code);
    }
    else
    {
        const Json* body =
            result.is_object() && result.contains("result") ? &result["result"] : &result;
        if (body->is_object() && body->value("isError", false))
            attrs["error.type"] = "tool_error";
    }
    finish();
    return result;
}

} // namespace fastmcpp::server
