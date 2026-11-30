#pragma once
/// @file client/messages.hpp
/// @brief Handlers for the messages a server sends a client: notifications
///        (log messages, progress, list changes, cancellations) and
///        transport-level errors.

#include "fastmcpp/types.hpp"

#include <exception>
#include <functional>
#include <optional>
#include <string>

namespace fastmcpp::client
{

/// A `notifications/message` from the server.
struct LogMessage
{
    std::string level; ///< debug, info, notice, warning, error, critical, alert, emergency
    std::optional<std::string> logger;
    Json data;
    std::optional<Json> meta;

    static LogMessage from_params(const Json& params)
    {
        LogMessage m;
        m.level = params.value("level", std::string("info"));
        if (params.contains("logger") && params["logger"].is_string())
            m.logger = params["logger"].get<std::string>();
        m.data = params.contains("data") ? params["data"] : Json();
        if (params.contains("_meta") && params["_meta"].is_object())
            m.meta = params["_meta"];
        return m;
    }
};

using LogHandler = std::function<void(const LogMessage&)>;

/// Routes a server log message by its level, as "Received INFO from server
/// (<logger>): <data>"; `notice` maps to info and `alert`/`emergency` to
/// critical. @p sink receives a Python logging level (10–50), the logger name
/// `fastmcp.client.from_server` and the text; by default it is written to stderr.
LogHandler default_log_handler(
    std::function<void(int level, const std::string& logger, const std::string& text)> sink =
        nullptr);

/// Receives every notification a server sends, and transport-level errors.
/// Override any hook: each notification first reaches on_message and
/// on_notification, then the hook for its method. Server-initiated
/// requests (sampling, elicitation, roots) never come here; the client's
/// callbacks answer those.
class MessageHandler
{
  public:
    virtual ~MessageHandler() = default;

    /// One JSON-RPC notification (`method`, `params`).
    void dispatch_notification(const Json& notification);
    /// A transport-level failure.
    void dispatch_exception(std::exception_ptr error);

    virtual void on_message(const Json* notification, std::exception_ptr error)
    {
        (void)notification;
        (void)error;
    }
    virtual void on_notification(const Json& notification)
    {
        (void)notification;
    }
    virtual void on_exception(std::exception_ptr error)
    {
        (void)error;
    }
    virtual void on_progress(const Json& params)
    {
        (void)params;
    }
    virtual void on_logging_message(const Json& params)
    {
        (void)params;
    }
    virtual void on_tool_list_changed(const Json& params)
    {
        (void)params;
    }
    virtual void on_resource_list_changed(const Json& params)
    {
        (void)params;
    }
    virtual void on_prompt_list_changed(const Json& params)
    {
        (void)params;
    }
    virtual void on_resource_updated(const Json& params)
    {
        (void)params;
    }
    virtual void on_cancelled(const Json& params)
    {
        (void)params;
    }
};

} // namespace fastmcpp::client
