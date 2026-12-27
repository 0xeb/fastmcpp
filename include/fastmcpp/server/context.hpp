#pragma once
#include "fastmcpp/prompts/prompt.hpp"
#include "fastmcpp/resources/resource.hpp"
#include "fastmcpp/server/elicitation.hpp"
#include "fastmcpp/server/request_notifications.hpp"
#include "fastmcpp/server/request_scope.hpp"
#include "fastmcpp/server/session.hpp"
#include "fastmcpp/types.hpp"

#include <any>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace fastmcpp
{
namespace providers::transforms
{
struct ComponentFilter;
}
namespace resources
{
class ResourceManager;
}
namespace prompts
{
class PromptManager;
}
} // namespace fastmcpp

namespace fastmcpp::server
{

enum class LogLevel
{
    Debug,
    Info,
    Warning,
    Error
};

enum class TransportType
{
    Stdio,
    Sse,
    StreamableHttp
};

// ============================================================================
// Sampling types (for Context.sample())
// ============================================================================

/// Message for sampling request
struct SamplingMessage
{
    std::string role;    // "user" or "assistant"
    std::string content; // Text content
};

/// Parameters for sampling request
struct SamplingParams
{
    std::optional<std::string> system_prompt;
    std::optional<float> temperature;
    std::optional<int> max_tokens;
    std::optional<std::vector<std::string>> model_preferences;
};

/// Result from sampling (text, image, or audio content)
struct SamplingResult
{
    std::string type;    // "text", "image", "audio"
    std::string content; // Text content or base64 data
    std::optional<std::string> mime_type;
};

/// Callback type for sampling: takes messages + params, returns result
using SamplingCallback =
    std::function<SamplingResult(const std::vector<SamplingMessage>&, const SamplingParams&)>;

// ============================================================================
// Elicitation types (for Context.elicit())
// ============================================================================

struct AcceptedElicitation
{
    fastmcpp::Json data;
};

struct DeclinedElicitation
{
};

struct CancelledElicitation
{
};

using ElicitationResult =
    std::variant<AcceptedElicitation, DeclinedElicitation, CancelledElicitation>;

/// Callback type for elicitation: takes user-facing message and elicitation schema,
/// returns an ElicitationResult describing the user response.
using ElicitationCallback =
    std::function<ElicitationResult(const std::string&, const fastmcpp::Json&)>;

/// Thin helper: build an ElicitationCallback that forwards requests
/// over a ServerSession using the MCP \"elicitation/request\" method.
/// Type adaptation is left to the caller.
inline ElicitationCallback
make_elicitation_callback(std::shared_ptr<ServerSession> session,
                          std::optional<std::string> related_request_id = std::nullopt,
                          std::chrono::milliseconds timeout = ServerSession::DEFAULT_TIMEOUT)
{
    if (!session)
        return {};

    return [session, related_request_id, timeout](const std::string& message,
                                                  const fastmcpp::Json& schema) -> ElicitationResult
    {
        fastmcpp::Json params = {{"message", message}, {"requestedSchema", schema}};
        if (related_request_id && !related_request_id->empty())
            params["related_request_id"] = *related_request_id;

        fastmcpp::Json response = session->send_request("elicitation/request", params, timeout);

        std::string action = response.value("action", std::string("accept"));
        fastmcpp::Json content =
            response.contains("content") ? response["content"] : fastmcpp::Json::object();

        if (action == "accept")
            return AcceptedElicitation{content};
        if (action == "decline")
            return DeclinedElicitation{};
        if (action == "cancel")
            return CancelledElicitation{};

        throw std::runtime_error("Unexpected elicitation action: " + action);
    };
}

inline std::string to_string(LogLevel level)
{
    switch (level)
    {
    case LogLevel::Debug:
        return "DEBUG";
    case LogLevel::Info:
        return "INFO";
    case LogLevel::Warning:
        return "WARNING";
    case LogLevel::Error:
        return "ERROR";
    default:
        return "UNKNOWN";
    }
}

/// Build a LogCallback that sends each Context log message to the client as
/// `notifications/message`: `level` in lower case, `logger`, and `data`
/// `{"msg": message, "extra": null}`. It rides the response stream of the
/// request being served (on the 2026-07-28 era only at the level the request
/// opted in to), else goes over @p session.
inline std::function<void(LogLevel, const std::string&, const std::string&)>
make_log_callback(std::shared_ptr<ServerSession> session = nullptr)
{
    return [session](LogLevel level, const std::string& message, const std::string& logger)
    {
        std::string name = to_string(level);
        for (auto& c : name)
            c = static_cast<char>(c - 'A' + 'a');
        fastmcpp::Json params = {{"level", name}, {"data", {{"msg", message}, {"extra", nullptr}}}};
        params["logger"] = logger.empty() ? fastmcpp::Json() : fastmcpp::Json(logger);
        if (send_request_notification(fastmcpp::Json{
                {"jsonrpc", "2.0"}, {"method", "notifications/message"}, {"params", params}}))
            return;
        if (session)
            session->send_notification("notifications/message", params);
    };
}

inline std::string to_string(TransportType transport)
{
    switch (transport)
    {
    case TransportType::Stdio:
        return "stdio";
    case TransportType::Sse:
        return "sse";
    case TransportType::StreamableHttp:
        return "streamable-http";
    default:
        return "unknown";
    }
}

using SessionState = std::unordered_map<std::string, std::any>;
using SessionStatePtr = std::shared_ptr<SessionState>;

using LogCallback = std::function<void(LogLevel, const std::string&, const std::string&)>;
using ProgressCallback =
    std::function<void(const std::string&, double, double, const std::string&)>;
using NotificationCallback = std::function<void(const std::string&, const Json&)>;

class Context
{
  public:
    Context(const resources::ResourceManager& rm, const prompts::PromptManager& pm);
    Context(const resources::ResourceManager& rm, const prompts::PromptManager& pm,
            std::optional<fastmcpp::Json> request_meta,
            std::optional<std::string> request_id = std::nullopt,
            std::optional<std::string> session_id = std::nullopt,
            std::optional<TransportType> transport = std::nullopt,
            SessionStatePtr session_state = nullptr);

    std::vector<resources::Resource> list_resources() const;
    std::vector<prompts::Prompt> list_prompts() const;
    std::string get_prompt(const std::string& name, const Json& arguments = {}) const;
    std::string read_resource(const std::string& uri) const;

    const std::optional<fastmcpp::Json>& request_meta() const
    {
        return request_meta_;
    }
    const std::optional<std::string>& request_id() const
    {
        return request_id_;
    }
    const std::optional<std::string>& session_id() const
    {
        return session_id_;
    }
    std::optional<std::string> transport() const
    {
        if (!transport_.has_value())
            return std::nullopt;
        return to_string(*transport_);
    }
    std::optional<TransportType> transport_type() const
    {
        return transport_;
    }

    /// Check whether the connected client advertised a capability extension.
    /// Expects extensions under request meta key "client_extensions".
    bool client_supports_extension(const std::string& extension_id) const
    {
        if (!request_meta_ || !request_meta_->is_object() || extension_id.empty())
            return false;
        if (!request_meta_->contains("client_extensions") ||
            !(*request_meta_)["client_extensions"].is_object())
            return false;
        const auto& extensions = (*request_meta_)["client_extensions"];
        return extensions.contains(extension_id);
    }

    std::optional<std::string> client_id() const
    {
        if (request_meta_.has_value() && request_meta_->contains("client_id"))
            return request_meta_->at("client_id").get<std::string>();
        return std::nullopt;
    }

    std::optional<std::string> progress_token() const
    {
        if (request_meta_.has_value() && request_meta_->contains("progressToken"))
        {
            const auto& token = request_meta_->at("progressToken");
            if (token.is_string())
                return token.get<std::string>();
            if (token.is_number())
                return std::to_string(token.get<int>());
        }
        return std::nullopt;
    }

    template <typename T>
    void set_state(const std::string& key, T&& value)
    {
        state_[key] = std::forward<T>(value);
    }

    std::any get_state(const std::string& key) const
    {
        auto it = state_.find(key);
        return it != state_.end() ? it->second : std::any{};
    }

    bool has_state(const std::string& key) const
    {
        return state_.count(key) > 0;
    }

    template <typename T>
    T get_state_or(const std::string& key, T default_value) const
    {
        auto it = state_.find(key);
        if (it != state_.end())
        {
            try
            {
                return std::any_cast<T>(it->second);
            }
            catch (const std::bad_any_cast&)
            {
                return default_value;
            }
        }
        return default_value;
    }

    /// Remove @p key from request state and, when present, session state.
    void delete_state(const std::string& key)
    {
        state_.erase(key);
        if (session_state_)
            session_state_->erase(key);
    }

    // ---------------------------------------------------------------------
    // The request being served (read from the handler's request scope)
    // ---------------------------------------------------------------------

    /// True while a background task (SEP-1686 or the tasks extension) runs
    /// this code.
    bool is_background_task() const;
    /// Poll at safe points in a long-running tool to stop cooperatively.
    /// The transport discards the result of an abandoned call.
    bool cancel_requested() const noexcept
    {
        return fastmcpp::server::cancel_requested();
    }
    /// The background task's id, when running in one.
    std::optional<std::string> task_id() const;
    /// The id of the request that started this execution: the current request,
    /// or the one that submitted the background task.
    std::optional<std::string> origin_request_id() const;
    /// This request's per-request opt-in settings for extension @p identifier
    /// (`_meta["io.modelcontextprotocol/clientCapabilities"].extensions`), or
    /// nullopt when the client did not opt it in.
    std::optional<Json> client_extension_settings(const std::string& identifier) const;
    /// The value the server's lifespan produced, or an empty object.
    Json lifespan_context() const;

    /// Enable/disable components for this client only (see
    /// FastMCP::enable_components). @throws std::runtime_error outside a
    /// request served by a FastMCP handler, or when nothing identifies the
    /// client.
    void enable_components(const providers::transforms::ComponentFilter& filter) const;
    void disable_components(const providers::transforms::ComponentFilter& filter) const;
    void reset_visibility() const;

    /// Close this request's response stream so the client reconnects with
    /// Last-Event-ID and resumes from the server's event store. A no-op unless
    /// the request is served over Streamable HTTP with an event store, by a
    /// client at protocol 2025-11-25 or later.
    void close_sse_stream() const;

    std::vector<std::string> state_keys() const
    {
        std::vector<std::string> keys;
        keys.reserve(state_.size());
        for (const auto& [key, _] : state_)
            keys.push_back(key);
        return keys;
    }

    // Session-scoped state (shared across all contexts in the same session)
    template <typename T>
    void set_session_state(const std::string& key, T&& value)
    {
        if (!session_state_)
            throw std::runtime_error("Session state not available");
        (*session_state_)[key] = std::forward<T>(value);
    }

    std::any get_session_state(const std::string& key) const
    {
        if (!session_state_)
            return {};
        auto it = session_state_->find(key);
        return it != session_state_->end() ? it->second : std::any{};
    }

    bool has_session_state(const std::string& key) const
    {
        return session_state_ && session_state_->count(key) > 0;
    }

    template <typename T>
    T get_session_state_or(const std::string& key, T default_value) const
    {
        if (!session_state_)
            return default_value;
        auto it = session_state_->find(key);
        if (it != session_state_->end())
        {
            try
            {
                return std::any_cast<T>(it->second);
            }
            catch (const std::bad_any_cast&)
            {
                return default_value;
            }
        }
        return default_value;
    }

    void set_log_callback(LogCallback callback)
    {
        log_callback_ = std::move(callback);
    }

    void log(LogLevel level, const std::string& message,
             const std::string& logger_name = "fastmcpp") const
    {
        if (log_callback_)
            log_callback_(level, message, logger_name);
    }

    void debug(const std::string& message, const std::string& logger = "fastmcpp") const
    {
        log(LogLevel::Debug, message, logger);
    }

    void info(const std::string& message, const std::string& logger = "fastmcpp") const
    {
        log(LogLevel::Info, message, logger);
    }

    void warning(const std::string& message, const std::string& logger = "fastmcpp") const
    {
        log(LogLevel::Warning, message, logger);
    }

    void error(const std::string& message, const std::string& logger = "fastmcpp") const
    {
        log(LogLevel::Error, message, logger);
    }

    void set_progress_callback(ProgressCallback callback)
    {
        progress_callback_ = std::move(callback);
    }

    void report_progress(double progress, double total = 100.0,
                         const std::string& message = "") const
    {
        if (progress_callback_)
        {
            auto token = progress_token();
            if (token.has_value())
                progress_callback_(*token, progress, total, message);
        }
    }

    void set_notification_callback(NotificationCallback callback)
    {
        notification_callback_ = std::move(callback);
    }

    void send_tool_list_changed() const
    {
        send_notification("notifications/tools/list_changed", Json::object());
    }

    void send_resource_list_changed() const
    {
        send_notification("notifications/resources/list_changed", Json::object());
    }

    void send_prompt_list_changed() const
    {
        send_notification("notifications/prompts/list_changed", Json::object());
    }

    // ========================================================================
    // Sampling API
    // ========================================================================

    /// Set the sampling callback (typically injected by server)
    void set_sampling_callback(SamplingCallback callback)
    {
        sampling_callback_ = std::move(callback);
    }

    /// Check if sampling is available
    bool has_sampling() const
    {
        return static_cast<bool>(sampling_callback_);
    }

    /// Request LLM completion from client
    /// @param messages The messages to send (string or SamplingMessage vector)
    /// @param params Optional sampling parameters
    /// @return SamplingResult with text/image/audio content
    /// @throws std::runtime_error if sampling not available
    SamplingResult sample(const std::string& message,
                          const SamplingParams& params = SamplingParams{}) const
    {
        std::vector<SamplingMessage> msgs = {{"user", message}};
        return sample(msgs, params);
    }

    SamplingResult sample(const std::vector<SamplingMessage>& messages,
                          const SamplingParams& params = SamplingParams{}) const
    {
        require_back_channel("sampling/createMessage");
        if (!sampling_callback_)
            throw std::runtime_error("Sampling not available: no sampling callback set");
        return sampling_callback_(messages, params);
    }

    /// Convenience: sample and return just the text content
    std::string sample_text(const std::string& message,
                            const SamplingParams& params = SamplingParams{}) const
    {
        auto result = sample(message, params);
        return result.content;
    }

    // ========================================================================
    // Elicitation API
    // ========================================================================

    /// Set the elicitation callback (typically injected by server).
    void set_elicitation_callback(ElicitationCallback callback)
    {
        elicitation_callback_ = std::move(callback);
    }

    /// Check if elicitation is available.
    bool has_elicitation() const
    {
        return static_cast<bool>(elicitation_callback_);
    }

    /// Request structured user input from client via elicitation.
    ///
    /// The base_schema should describe the desired response object; defaults are
    /// preserved and required fields are recomputed by get_elicitation_schema().
    ///
    /// @throws std::runtime_error if elicitation is not available.
    ElicitationResult elicit(const std::string& message,
                             const fastmcpp::Json& base_schema = fastmcpp::Json::object()) const
    {
        if (is_modern_protocol())
            throw std::runtime_error("elicitation via server-initiated requests is unavailable on "
                                     "2026-07-28 connections.");
        if (!elicitation_callback_)
            throw std::runtime_error("Elicitation not available: no elicitation callback set");

        fastmcpp::Json schema = get_elicitation_schema(base_schema);
        return elicitation_callback_(message, schema);
    }

    /// Protocol revision the current request arrived on (from the request
    /// envelope on the sessionless era); nullopt on the handshake era.
    std::optional<std::string> protocol_version() const
    {
        if (request_meta_ && request_meta_->is_object() &&
            request_meta_->contains("io.modelcontextprotocol/protocolVersion") &&
            (*request_meta_)["io.modelcontextprotocol/protocolVersion"].is_string())
            return (*request_meta_)["io.modelcontextprotocol/protocolVersion"].get<std::string>();
        return std::nullopt;
    }

    /// True when the current request is on the sessionless 2026-07-28 era, which
    /// has no channel for server-initiated requests.
    bool is_modern_protocol() const
    {
        return request_meta_ && request_meta_->is_object() &&
               request_meta_->value("fastmcpp/protocolEra", std::string()) == "modern";
    }

    /// The client's answers to what this tool asked for on the previous round
    /// (keyed as asked); nullopt on the first round. Ask by returning
    /// mcp::input_required(...).
    std::optional<fastmcpp::Json> input_responses() const
    {
        if (request_meta_ && request_meta_->is_object())
        {
            auto it = request_meta_->find("fastmcpp/inputResponses");
            if (it != request_meta_->end() && !it->is_null())
                return *it;
        }
        return std::nullopt;
    }

    /// The `requestState` this tool returned on the previous round, as
    /// plaintext (the server seals it on the wire); nullopt on the first round.
    std::optional<std::string> request_state() const
    {
        if (request_meta_ && request_meta_->is_object())
        {
            auto it = request_meta_->find("fastmcpp/requestState");
            if (it != request_meta_->end() && it->is_string())
                return it->get<std::string>();
        }
        return std::nullopt;
    }

  private:
    /// Server-initiated requests need a back-channel the sessionless era does
    /// not have; fail before sending rather than hang waiting for a reply.
    void require_back_channel(const std::string& method) const
    {
        if (is_modern_protocol())
            throw std::runtime_error("Cannot send '" + method +
                                     "': this transport context has no back-channel for "
                                     "server-initiated requests.");
    }

  public:
  private:
    void send_notification(const std::string& method, const Json& params) const
    {
        if (notification_callback_)
            notification_callback_(method, params);
    }

    const resources::ResourceManager* resource_mgr_;
    const prompts::PromptManager* prompt_mgr_;
    std::optional<fastmcpp::Json> request_meta_;
    std::optional<std::string> request_id_;
    std::optional<std::string> session_id_;
    std::optional<TransportType> transport_;
    mutable std::unordered_map<std::string, std::any> state_;
    SessionStatePtr session_state_;
    LogCallback log_callback_;
    ProgressCallback progress_callback_;
    NotificationCallback notification_callback_;
    SamplingCallback sampling_callback_;
    ElicitationCallback elicitation_callback_;
};

} // namespace fastmcpp::server
