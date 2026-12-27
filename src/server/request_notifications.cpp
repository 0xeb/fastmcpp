#include "fastmcpp/server/request_notifications.hpp"

#include <algorithm>
#include <array>

namespace fastmcpp::server
{

namespace
{
thread_local std::shared_ptr<const RequestNotifier> t_notifier;

constexpr std::array<const char*, 8> kLevels = {"debug", "info",     "notice", "warning",
                                                "error", "critical", "alert",  "emergency"};

int level_index(const std::string& level)
{
    for (std::size_t i = 0; i < kLevels.size(); ++i)
        if (level == kLevels[i])
            return static_cast<int>(i);
    return -1;
}
} // namespace

RequestNotifierScope::RequestNotifierScope(std::shared_ptr<const RequestNotifier> notifier)
    : previous_(std::move(t_notifier))
{
    t_notifier = std::move(notifier);
}

RequestNotifierScope::~RequestNotifierScope()
{
    t_notifier = std::move(previous_);
}

std::shared_ptr<const RequestNotifier> current_request_notifier()
{
    return t_notifier;
}

bool cancel_requested() noexcept
{
    return t_notifier && t_notifier->cancellation && t_notifier->cancellation->load();
}

std::string requested_log_level(const Json& params)
{
    if (params.is_object() && params.contains("_meta") && params["_meta"].is_object())
    {
        auto it = params["_meta"].find("io.modelcontextprotocol/logLevel");
        if (it != params["_meta"].end() && it->is_string() &&
            level_index(it->get<std::string>()) >= 0)
            return it->get<std::string>();
    }
    return "none";
}

bool log_level_allowed(const RequestNotifier& notifier, const std::string& level)
{
    if (!notifier.min_log_level)
        return true;
    const int min = level_index(*notifier.min_log_level);
    const int at = level_index(level);
    return min >= 0 && at >= min;
}

bool close_request_stream()
{
    auto notifier = t_notifier;
    if (!notifier || !notifier->close_stream || cancel_requested())
        return false;
    notifier->close_stream();
    return true;
}

bool send_request_notification(const Json& notification)
{
    auto notifier = t_notifier;
    if (cancel_requested())
        return true;
    if (!notifier || !notifier->send)
        return false;
    if (notification.value("method", std::string()) == "notifications/message")
    {
        const Json params = notification.value("params", Json::object());
        if (!log_level_allowed(*notifier, params.value("level", std::string("info"))))
            return true;
    }
    notifier->send(notification);
    return true;
}

} // namespace fastmcpp::server
