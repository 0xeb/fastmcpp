#include "fastmcpp/client/messages.hpp"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <map>

namespace fastmcpp::client
{

LogHandler default_log_handler(
    std::function<void(int level, const std::string& logger, const std::string& text)> sink)
{
    if (!sink)
        sink = [](int level, const std::string& logger, const std::string& text)
        {
            const char* name = level >= 50   ? "CRITICAL"
                               : level >= 40 ? "ERROR"
                               : level >= 30 ? "WARNING"
                               : level >= 20 ? "INFO"
                                             : "DEBUG";
            std::cerr << name << ":" << logger << ":" << text << std::endl;
        };
    return [sink](const LogMessage& message)
    {
        static const std::map<std::string, int> levels = {
            {"debug", 10}, {"info", 20},     {"notice", 20}, {"warning", 30},
            {"error", 40}, {"critical", 50}, {"alert", 50},  {"emergency", 50},
        };
        std::string lower = message.level, upper = message.level;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::transform(upper.begin(), upper.end(), upper.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        auto it = levels.find(lower);
        std::string prefix = "Received " + upper + " from server";
        if (message.logger && !message.logger->empty())
            prefix += " (" + *message.logger + ")";
        const std::string data =
            message.data.is_string() ? message.data.get<std::string>() : message.data.dump();
        sink(it == levels.end() ? 20 : it->second, "fastmcp.client.from_server",
             prefix + ": " + data);
    };
}

void MessageHandler::dispatch_notification(const Json& notification)
{
    on_message(&notification, nullptr);
    on_notification(notification);
    const std::string method = notification.value("method", std::string());
    const Json params = notification.contains("params") && notification["params"].is_object()
                            ? notification["params"]
                            : Json::object();
    if (method == "notifications/cancelled")
        on_cancelled(params);
    else if (method == "notifications/progress")
        on_progress(params);
    else if (method == "notifications/message")
        on_logging_message(params);
    else if (method == "notifications/tools/list_changed")
        on_tool_list_changed(params);
    else if (method == "notifications/resources/list_changed")
        on_resource_list_changed(params);
    else if (method == "notifications/prompts/list_changed")
        on_prompt_list_changed(params);
    else if (method == "notifications/resources/updated")
        on_resource_updated(params);
}

void MessageHandler::dispatch_exception(std::exception_ptr error)
{
    on_message(nullptr, error);
    on_exception(error);
}

} // namespace fastmcpp::client
