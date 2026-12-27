#pragma once

#include "fastmcpp/server/request_notifications.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace fastmcpp::server::detail
{

/// Each transport owns one registry. Only a validated session may address its
/// own requests. Sessionless HTTP accepts no cancellation by request id.
class RunningCalls
{
    using Key = std::pair<std::string, std::string>;
    using Flag = std::shared_ptr<std::atomic_bool>;

    std::mutex mutex_;
    std::multimap<Key, Flag> active_;
    bool stopping_ = false;

    static std::string id_key(const Json& id)
    {
        // A peer may echo a numeric id as a decimal string.
        if (!id.is_string())
            return id.dump();
        const auto& text = id.get_ref<const std::string&>();
        const auto first = text.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
            return text;
        const auto end = text.find_last_not_of(" \t\r\n") + 1;
        const auto start = first + (text[first] == '-' || text[first] == '+');
        if (start == end || text.find_first_not_of("0123456789", start) < end)
            return text;
        const auto nonzero = text.find_first_not_of('0', start);
        if (nonzero >= end)
            return "0";
        return (text[first] == '-' ? "-" : "") + text.substr(nonzero, end - nonzero);
    }

  public:
    /// Register before handing the request to a worker. Completion and
    /// cancellation race under the same lock, so late cancels have no effect.
    class Call
    {
        RunningCalls& owner_;
        std::multimap<Key, Flag>::iterator entry_;
        Flag flag_;

        bool finish()
        {
            if (!flag_)
                return false;
            std::lock_guard<std::mutex> lock(owner_.mutex_);
            owner_.active_.erase(entry_);
            return std::exchange(flag_, nullptr)->load();
        }

      public:
        Call(RunningCalls& owner, const std::string& session, const Json& message) : owner_(owner)
        {
            if (!message.is_object() || message.value("method", Json()) != "tools/call" ||
                !message.contains("id") ||
                !(message["id"].is_string() || message["id"].is_number_integer()))
                return;
            Key key{session, id_key(message["id"])};
            std::lock_guard<std::mutex> lock(owner_.mutex_);
            flag_ = std::make_shared<std::atomic_bool>(owner_.stopping_);
            entry_ = owner_.active_.emplace(std::move(key), flag_);
        }
        ~Call()
        {
            finish();
        }
        Call(const Call&) = delete;
        Call& operator=(const Call&) = delete;

        template <class Handler>
        std::optional<Json> run(std::shared_ptr<RequestNotifier> notifier, Handler&& handler)
        {
            notifier->cancellation = flag_;
            RequestNotifierScope scope(std::move(notifier));
            try
            {
                if (cancel_requested())
                    return std::nullopt;
                Json result = handler();
                if (!finish())
                    return result;
            }
            catch (...)
            {
                if (!finish())
                    throw;
            }
            return std::nullopt;
        }
    };

    bool cancel(const std::string& session, const Json& notification)
    {
        if (notification.value("method", Json()) != "notifications/cancelled" ||
            !notification.contains("params") || !notification["params"].contains("requestId"))
            return false;
        const auto& id = notification["params"]["requestId"];
        if (!id.is_string() && !id.is_number_integer())
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        auto range = active_.equal_range({session, id_key(id)});
        for (auto it = range.first; it != range.second; ++it)
            it->second->store(true);
        return range.first != range.second;
    }

    void close_session(const std::string& session)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [key, flag] : active_)
            if (key.first == session)
                flag->store(true);
    }

    void start()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = false;
    }

    void stop()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        for (const auto& entry : active_)
            entry.second->store(true);
    }
};

} // namespace fastmcpp::server::detail
