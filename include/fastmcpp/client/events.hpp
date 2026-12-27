#pragma once
/// @file client/events.hpp
/// @brief Client side of the MCP Events extension (SEP-3415): list event
///        types, poll them, and subscribe by poll or push.
/// @details Experimental, 2026-07-28 connections only. Opt the client in
///          before connecting, then list, poll or subscribe:
///
/// @code
/// client::Client c(std::make_unique<client::StreamableHttpTransport>(url));
/// client::events::enable(c);
/// c.connect();
/// for (const auto& type : client::events::list_events(c))
///     std::cout << type.name << "\n";
/// client::events::EventSubscription sub(c, "build.finished", {{"repo", "api"}});
/// while (auto event = sub.next(std::chrono::seconds(30)))
///     std::cout << event->data.dump() << "\n";
/// @endcode

#include "fastmcpp/client/client.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/mcp/envelope.hpp"
#include "fastmcpp/mcp/subscriptions.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/types.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fastmcpp::client::events
{

inline constexpr const char* kExtensionId = "io.modelcontextprotocol/events";
inline constexpr int kNotFound = -32023;
inline constexpr int kForbidden = -32024;
inline constexpr int kResourceExhausted = -32025;
inline constexpr int kUnsupported = -32026;
inline constexpr int kAutoPaginationMaxPages = 250;

/// An event type a server offers, as `events/list` lists it.
struct EventType
{
    std::string name;
    std::optional<std::string> description;
    std::vector<std::string> delivery;
    std::optional<Json> input_schema;
    std::optional<Json> payload_schema;
    std::optional<Json> meta;

    bool offers(const std::string& mode) const
    {
        for (const auto& d : delivery)
            if (d == mode)
                return true;
        return false;
    }
};

/// One delivered event.
struct EventOccurrence
{
    std::string event_id;
    std::string name;
    std::string timestamp;
    Json data = Json::object();
    std::optional<Json> meta;
};

struct ListEventsResult
{
    std::vector<EventType> events;
    std::optional<std::string> next_cursor;
};

struct PollEventsResult
{
    std::vector<EventOccurrence> events;
    std::optional<std::string> cursor;
    bool truncated{false};
    bool has_more{false};
    int next_poll_ms{0};
};

/// A push subscription's consumer fell so far behind that frames were lost.
/// The subscription has ended; resubscribe from its cursor().
struct EventBacklogFullError : public fastmcpp::Error
{
    using fastmcpp::Error::Error;
};

/// The server ended a push subscription with `notifications/events/terminated`.
struct SubscriptionTerminated : public fastmcpp::RpcError
{
    using fastmcpp::RpcError::RpcError;
};

namespace detail
{

/// Per client: argument path -> x-mcp-header token for each listed event type.
class HeaderMaps
{
  public:
    static HeaderMaps& of(Client& client)
    {
        return client.extension_state<HeaderMaps>(kExtensionId);
    }

    void set(const std::string& name, mcp::XMcpHeaderMap map)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        maps_[name] = std::move(map);
    }

    bool has(const std::string& name) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return maps_.count(name) > 0;
    }

    mcp::HeaderList headers(const std::string& name, const Json& arguments) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = maps_.find(name);
        if (it == maps_.end() || it->second.empty() || !arguments.is_object() || arguments.empty())
            return {};
        return mcp::mcp_param_headers(it->second, arguments);
    }

  private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, mcp::XMcpHeaderMap> maps_;
};

inline std::string strip_rpc_prefix(const std::string& message)
{
    static const std::string prefix = "JSON-RPC error: ";
    return message.rfind(prefix, 0) == 0 ? message.substr(prefix.size()) : message;
}

inline const Json& body_of(const Json& response)
{
    if (response.is_object() && response.contains("jsonrpc") && response.contains("result"))
        return response["result"];
    return response;
}

inline std::optional<std::string> opt_string(const Json& j, const char* key)
{
    if (j.contains(key) && j[key].is_string())
        return j[key].get<std::string>();
    return std::nullopt;
}

inline EventType parse_type(const Json& j)
{
    EventType t;
    t.name = j.value("name", std::string());
    t.description = opt_string(j, "description");
    if (j.contains("delivery") && j["delivery"].is_array())
        for (const auto& d : j["delivery"])
            if (d.is_string())
                t.delivery.push_back(d.get<std::string>());
    if (j.contains("inputSchema") && !j["inputSchema"].is_null())
        t.input_schema = j["inputSchema"];
    if (j.contains("payloadSchema") && !j["payloadSchema"].is_null())
        t.payload_schema = j["payloadSchema"];
    if (j.contains("_meta") && !j["_meta"].is_null())
        t.meta = j["_meta"];
    return t;
}

inline EventOccurrence parse_occurrence(const Json& j)
{
    EventOccurrence e;
    e.event_id = j.value("eventId", std::string());
    e.name = j.value("name", std::string());
    e.timestamp = j.value("timestamp", std::string());
    if (j.contains("data") && j["data"].is_object())
        e.data = j["data"];
    if (j.contains("_meta") && j["_meta"].is_object())
        e.meta = j["_meta"];
    return e;
}

inline void require_extension(const Client& client)
{
    if (!client.server_info())
        throw std::runtime_error("Client is not connected. Call connect() first.");
    if (!client.is_modern())
        throw std::runtime_error("The Events extension requires a modern MCP connection");
    if (!client.extensions().count(kExtensionId))
        throw std::runtime_error("This client did not opt into the Events extension; call "
                                 "client::events::enable(client) before connecting");
    const auto& extensions = client.server_info()->capabilities.extensions;
    if (!extensions || !extensions->is_object() || !extensions->contains(kExtensionId))
        throw std::runtime_error("The server does not advertise the Events extension");
}

inline mcp::HeaderList routing_headers(Client& client, const std::string& name,
                                       const Json& arguments)
{
    mcp::HeaderList headers{{"Mcp-Name", mcp::encode_header_value(name)}};
    for (auto& header : HeaderMaps::of(client).headers(name, arguments))
        headers.push_back(std::move(header));
    return headers;
}

} // namespace detail

/// Opt @p client into the Events extension (do this before connect()).
inline void enable(Client& client)
{
    client.set_extension(kExtensionId, Json::object());
}

/// Send one `events/list` request. Event types whose x-mcp-header annotations
/// are invalid are dropped, as the extension requires; the others' header maps
/// are recorded so polls and streams send the right `Mcp-Param-*` headers.
/// @throws std::runtime_error when the client is disconnected or Events was
///         not negotiated; fastmcpp::RpcError when the server refuses.
inline ListEventsResult list_events_mcp(Client& client,
                                        const std::optional<std::string>& cursor = std::nullopt)
{
    detail::require_extension(client);
    auto span = telemetry::client_span("events/list", "events/list", "");
    Json payload = Json::object();
    if (cursor)
        payload["cursor"] = *cursor;
    if (auto meta = telemetry::inject_trace_context(std::nullopt))
        payload["_meta"] = *meta;
    const Json response = client.call("events/list", payload);
    const Json& body = detail::body_of(response);
    ListEventsResult result;
    auto& maps = detail::HeaderMaps::of(client);
    if (body.contains("events") && body["events"].is_array())
        for (const auto& entry : body["events"])
        {
            EventType type = detail::parse_type(entry);
            const Json schema = type.input_schema ? *type.input_schema : Json();
            if (mcp::find_invalid_x_mcp_header(schema))
                continue;
            maps.set(type.name, mcp::x_mcp_header_map(schema));
            result.events.push_back(std::move(type));
        }
    result.next_cursor = detail::opt_string(body, "nextCursor");
    return result;
}

/// Every event type the server offers, following pagination.
/// @throws std::runtime_error at @p max_pages pages.
inline std::vector<EventType> list_events(Client& client, int max_pages = kAutoPaginationMaxPages)
{
    std::vector<EventType> all;
    std::optional<std::string> cursor;
    for (int page = 0; page < max_pages; ++page)
    {
        auto result = list_events_mcp(client, cursor);
        for (auto& type : result.events)
            all.push_back(std::move(type));
        if (!result.next_cursor || result.next_cursor == cursor)
            return all;
        cursor = result.next_cursor;
    }
    throw std::runtime_error("Reached auto-pagination limit (" + std::to_string(max_pages) +
                             " pages) for list_events. Use list_events_mcp() for manual "
                             "pagination, or increase max_pages.");
}

struct PollOptions
{
    std::optional<std::string> cursor;
    std::optional<long long> max_age_ms;
    std::optional<long long> max_events;
};

/// Send one `events/poll` request. A nullopt cursor starts from now: the
/// server returns no events and a cursor for later polls.
inline PollEventsResult poll_events_mcp(Client& client, const std::string& name,
                                        const Json& arguments = nullptr,
                                        const PollOptions& options = {})
{
    detail::require_extension(client);
    auto span = telemetry::client_span("events/poll " + name, "events/poll", name);
    Json payload = {{"name", name}};
    if (!arguments.is_null())
        payload["arguments"] = arguments;
    if (options.cursor)
        payload["cursor"] = *options.cursor;
    if (options.max_age_ms)
        payload["maxAgeMs"] = *options.max_age_ms;
    if (options.max_events)
        payload["maxEvents"] = *options.max_events;
    if (auto meta = telemetry::inject_trace_context(std::nullopt))
        payload["_meta"] = *meta;
    Json response;
    {
        RequestHeaderScope scope(detail::routing_headers(client, name, arguments));
        response = client.call("events/poll", payload);
    }
    const Json& body = detail::body_of(response);
    PollEventsResult result;
    if (body.contains("events") && body["events"].is_array())
        for (const auto& entry : body["events"])
            result.events.push_back(detail::parse_occurrence(entry));
    result.cursor = detail::opt_string(body, "cursor");
    result.truncated = body.value("truncated", false);
    result.has_more = body.value("hasMore", false);
    result.next_poll_ms = body.contains("nextPollMs") && body["nextPollMs"].is_number_integer()
                              ? body["nextPollMs"].get<int>()
                              : 0;
    return result;
}

struct WebhookOptions
{
    std::optional<std::string> cursor;
    std::optional<long long> max_age_ms;
    std::optional<long long> ttl_ms;
};

struct WebhookSubscription
{
    std::string id;
    std::optional<std::string> refresh_before;
    std::optional<std::string> cursor;
    bool truncated{false};
    std::optional<Json> delivery_status;
};

namespace detail
{
inline Json webhook_request(Client& client, const std::string& method, const std::string& name,
                            const Json& arguments, Json payload)
{
    require_extension(client);
    if (!HeaderMaps::of(client).has(name))
        list_events(client);
    auto span = telemetry::client_span(method + " " + name, method, name);
    payload["name"] = name;
    if (!arguments.is_null())
        payload["arguments"] = arguments;
    if (auto meta = telemetry::inject_trace_context(std::nullopt))
        payload["_meta"] = *meta;
    RequestHeaderScope scope(routing_headers(client, name, arguments));
    auto response = client.call(method, payload);
    return body_of(response);
}
} // namespace detail

/// Create or refresh a lease. Persist the returned cursor to resume delivery.
inline WebhookSubscription subscribe_webhook(Client& client, const std::string& name,
                                             const std::string& url, const std::string& secret,
                                             const Json& arguments = nullptr,
                                             const WebhookOptions& options = {})
{
    if (options.max_age_ms.value_or(0) < 0 || options.ttl_ms.value_or(0) < 0)
        throw std::invalid_argument("Webhook max_age_ms and ttl_ms must be nonnegative");
    Json payload = {{"delivery", {{"mode", "webhook"}, {"url", url}, {"secret", secret}}}};
    if (options.cursor)
        payload["cursor"] = *options.cursor;
    if (options.max_age_ms)
        payload["maxAgeMs"] = *options.max_age_ms;
    if (options.ttl_ms)
        payload["ttlMs"] = *options.ttl_ms;
    const Json body =
        detail::webhook_request(client, "events/subscribe", name, arguments, std::move(payload));
    WebhookSubscription result;
    result.id = body.at("id").get<std::string>();
    result.refresh_before = detail::opt_string(body, "refreshBefore");
    result.cursor = detail::opt_string(body, "cursor");
    result.truncated = body.value("truncated", false);
    if (body.contains("deliveryStatus") && body["deliveryStatus"].is_object())
        result.delivery_status = body["deliveryStatus"];
    return result;
}

inline void unsubscribe_webhook(Client& client, const std::string& name, const std::string& url,
                                const Json& arguments = nullptr)
{
    detail::webhook_request(client, "events/unsubscribe", name, arguments,
                            {{"delivery", {{"url", url}}}});
}

/// How a subscription receives its events.
enum class Delivery
{
    Auto, ///< Push when the event type offers it, poll otherwise.
    Poll,
    Push,
};

struct SubscribeOptions
{
    /// Position to resume from; nullopt starts from now.
    std::optional<std::string> cursor;
    std::optional<long long> max_age_ms;
    /// Cap on the number of events per poll.
    std::optional<long long> max_events;
    /// Shortest wait between polls, whatever the server recommends.
    std::chrono::milliseconds min_poll_interval{1000};
    Delivery delivery{Delivery::Auto};
};

/// One subscription to an event type. Iterate it with next(); destroying it
/// (or close()) ends the subscription.
///
/// cursor() is the position to resume from: at or before the last event
/// returned, never after one not yet returned. truncated() is set once the
/// server reported skipping events the cursor asked for.
///
/// With push delivery a background thread holds an `events/stream` request
/// open; a stream that is cut off or goes quiet for three heartbeats is
/// reopened from the cursor up to four times in a row (with jittered backoff)
/// before next() raises. Events already returned are dropped by event id.
class EventSubscription
{
  public:
    EventSubscription(Client& client, std::string name, Json arguments = nullptr,
                      SubscribeOptions options = {})
        : client_(client), name_(std::move(name)), arguments_(std::move(arguments)),
          options_(std::move(options)), state_(std::make_shared<State>())
    {
        state_->cursor = options_.cursor;
    }

    ~EventSubscription()
    {
        close();
    }

    EventSubscription(const EventSubscription&) = delete;
    EventSubscription& operator=(const EventSubscription&) = delete;

    const std::string& name() const
    {
        return name_;
    }

    std::optional<std::string> cursor() const
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->cursor;
    }

    bool truncated() const
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->truncated;
    }

    /// The delivery in use once started (Poll or Push), else Auto.
    Delivery delivery() const
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->mode;
    }

    /// The next event, or nullopt when nothing arrived within @p wait.
    /// @throws fastmcpp::RpcError when the server refuses or ends the
    ///         subscription (SubscriptionTerminated for a termination),
    ///         EventBacklogFullError when push frames were lost, or the
    ///         transport's error when the server cannot be reached.
    std::optional<EventOccurrence> next(std::chrono::milliseconds wait)
    {
        start();
        const auto deadline = std::chrono::steady_clock::now() + wait;
        if (mode_ == Delivery::Push)
        {
            auto event = next_pushed(deadline);
            // A push refused as Unsupported goes on as a poll.
            if (event || mode_ == Delivery::Push)
                return event;
        }
        if (ended_)
            return std::nullopt;
        return next_polled(deadline);
    }

    /// True once the server closed a push stream gracefully, or close() was
    /// called: next() returns nothing more.
    bool ended() const
    {
        return ended_ || closed();
    }

    /// End the subscription. Idempotent.
    void close()
    {
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->closed = true;
            if (state_->cancel)
                state_->cancel->cancel();
        }
        state_->cv.notify_all();
        if (driver_.joinable())
            driver_.join();
    }

  private:
    struct Frame
    {
        std::string kind;
        Json params;
    };

    struct State
    {
        mutable std::mutex mutex;
        std::condition_variable cv;
        std::deque<Frame> frames;
        bool stream_done{false};
        std::exception_ptr failure;
        bool overflowed{false};
        bool closed{false};
        std::shared_ptr<StreamCancel> cancel;
        std::optional<std::string> cursor;
        bool truncated{false};
        Delivery mode{Delivery::Auto};
    };

    static constexpr std::size_t kMaxPendingFrames = 1024;
    static constexpr std::size_t kRememberedEventIds = 1024;
    static constexpr int kMaxReconnects = 4;
    static constexpr std::chrono::milliseconds kActivationTimeout{90000};
    static constexpr std::chrono::milliseconds kHealthyStream{10000};

    void start()
    {
        if (mode_ != Delivery::Auto)
            return;
        detail::require_extension(client_);
        Delivery mode = options_.delivery;
        if (mode == Delivery::Auto)
        {
            mode = Delivery::Poll;
            for (const auto& type : list_events(client_))
                if (type.name == name_ && type.offers("push"))
                    mode = Delivery::Push;
        }
        else if (!detail::HeaderMaps::of(client_).has(name_))
        {
            // Listing records which arguments travel as Mcp-Param-* headers.
            (void)list_events(client_);
        }
        if (mode == Delivery::Push && !client_.can_stream())
        {
            if (options_.delivery == Delivery::Push)
                throw ListenNotSupportedError(client_.negotiated_protocol_version());
            mode = Delivery::Poll;
        }
        set_mode(mode);
    }

    void set_mode(Delivery mode)
    {
        mode_ = mode;
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->mode = mode;
    }

    bool is_new(const EventOccurrence& event)
    {
        if (seen_set_.count(event.event_id))
            return false;
        seen_set_.insert(event.event_id);
        seen_.push_back(event.event_id);
        if (seen_.size() > kRememberedEventIds)
        {
            seen_set_.erase(seen_.front());
            seen_.pop_front();
        }
        return true;
    }

    void set_cursor(const std::optional<std::string>& cursor)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->cursor = cursor;
    }

    void note_gap()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->truncated = true;
    }

    bool closed() const
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->closed;
    }

    // -- poll ---------------------------------------------------------------

    std::optional<EventOccurrence> next_polled(std::chrono::steady_clock::time_point deadline)
    {
        bool relisted = false;
        while (!closed())
        {
            if (!ready_.empty())
            {
                EventOccurrence event = std::move(ready_.front());
                ready_.pop_front();
                // The cursor moves with the batch's last event.
                if (ready_.empty())
                    set_cursor(batch_cursor_);
                is_new(event);
                return event;
            }
            const auto now = std::chrono::steady_clock::now();
            if (next_poll_at_ > now)
            {
                if (deadline <= now)
                    return std::nullopt;
                std::unique_lock<std::mutex> lock(state_->mutex);
                state_->cv.wait_until(lock, std::min(deadline, next_poll_at_),
                                      [&] { return state_->closed; });
                continue;
            }
            PollEventsResult result;
            try
            {
                PollOptions poll;
                poll.cursor = cursor();
                poll.max_age_ms = options_.max_age_ms;
                poll.max_events = options_.max_events;
                result = poll_events_mcp(client_, name_, arguments_, poll);
            }
            catch (const fastmcpp::RpcError& error)
            {
                // On HeaderMismatch list again and retry with the headers the
                // current inputSchema asks for. Once.
                if (error.code() != mcp::kHeaderMismatch || relisted)
                    throw;
                relisted = true;
                (void)list_events(client_);
                continue;
            }
            relisted = false;
            if (result.truncated)
                note_gap();
            std::unordered_set<std::string> batch_ids;
            for (auto& event : result.events)
                if (!seen_set_.count(event.event_id) && batch_ids.insert(event.event_id).second)
                    ready_.push_back(std::move(event));
            batch_cursor_ = result.cursor;
            if (ready_.empty())
                set_cursor(result.cursor);
            if (result.has_more)
                next_poll_at_ = std::chrono::steady_clock::now();
            else
                next_poll_at_ = std::chrono::steady_clock::now() +
                                std::max(std::chrono::milliseconds(result.next_poll_ms),
                                         options_.min_poll_interval);
        }
        return std::nullopt;
    }

    // -- push ---------------------------------------------------------------

    std::optional<EventOccurrence> next_pushed(std::chrono::steady_clock::time_point deadline)
    {
        while (!closed() && !ended_)
        {
            if (!driver_.joinable() || stream_ended_)
            {
                if (driver_.joinable())
                    driver_.join();
                if (!reopen())
                    return std::nullopt;
            }
            Frame frame;
            {
                std::unique_lock<std::mutex> lock(state_->mutex);
                const auto quiet_deadline = last_frame_at_ + quiet_limit_;
                state_->cv.wait_until(
                    lock, std::min(deadline, quiet_deadline), [&]
                    { return state_->closed || !state_->frames.empty() || state_->stream_done; });
                if (state_->closed)
                    return std::nullopt;
                if (state_->frames.empty())
                {
                    if (state_->stream_done)
                    {
                        stream_ended_ = true;
                        continue;
                    }
                    if (std::chrono::steady_clock::now() >= quiet_deadline)
                    {
                        went_quiet_ = true;
                        stream_ended_ = true;
                        if (state_->cancel)
                            state_->cancel->cancel();
                        continue;
                    }
                    return std::nullopt;
                }
                frame = std::move(state_->frames.front());
                state_->frames.pop_front();
            }
            last_frame_at_ = std::chrono::steady_clock::now();
            const Json& p = frame.params;
            if (frame.kind == "active")
            {
                set_cursor(detail::opt_string(p, "cursor"));
                relisted_ = false;
                if (p.value("truncated", false))
                    note_gap();
                if (p.contains("heartbeatMs") && p["heartbeatMs"].is_number_integer() &&
                    p["heartbeatMs"].get<long long>() > 0)
                    quiet_limit_ = std::chrono::milliseconds(3 * p["heartbeatMs"].get<long long>());
            }
            else if (frame.kind == "heartbeat")
                set_cursor(detail::opt_string(p, "cursor"));
            else if (frame.kind == "event")
            {
                EventOccurrence event = detail::parse_occurrence(p);
                Json meta =
                    p.contains("_meta") && p["_meta"].is_object() ? p["_meta"] : Json::object();
                meta.erase(mcp::kSubscriptionIdMetaKey);
                event.meta = meta.empty() ? std::nullopt : std::optional<Json>(meta);
                const auto after = detail::opt_string(p, "cursor");
                set_cursor(after);
                if (is_new(event))
                {
                    // Only a batch's last event moves the cursor, so a stream
                    // that keeps dropping inside one batch never counts as
                    // progress.
                    if (after != opened_from_)
                        progressed_ = true;
                    return event;
                }
            }
            else if (frame.kind == "terminated")
            {
                const Json error =
                    p.contains("error") && p["error"].is_object() ? p["error"] : Json::object();
                stop_stream();
                throw SubscriptionTerminated(
                    error.value("message", std::string("Subscription terminated")),
                    error.contains("code") && error["code"].is_number_integer()
                        ? error["code"].get<int>()
                        : mcp::kInternalError,
                    error.contains("data") ? error["data"] : Json());
            }
        }
        return std::nullopt;
    }

    void stop_stream()
    {
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->cancel)
                state_->cancel->cancel();
        }
        if (driver_.joinable())
            driver_.join();
        stream_ended_ = true;
    }

    /// Open the first stream, or decide how a stream that ended goes on.
    /// Returns false once the subscription is over without an error.
    bool reopen()
    {
        if (driver_started_)
        {
            std::exception_ptr failure;
            bool overflowed = false;
            {
                std::lock_guard<std::mutex> lock(state_->mutex);
                failure = state_->failure;
                overflowed = state_->overflowed;
            }
            if (overflowed)
                throw EventBacklogFullError("Event stream for '" + name_ +
                                            "' fell behind and lost events; resubscribe from "
                                            "its cursor");
            std::string reason;
            if (failure)
            {
                try
                {
                    std::rethrow_exception(failure);
                }
                catch (const ListenNotSupportedError&)
                {
                    throw;
                }
                catch (const fastmcpp::RpcError& error)
                {
                    if (error.code() == mcp::kHeaderMismatch && !relisted_)
                    {
                        relisted_ = true;
                        (void)list_events(client_);
                        return open_stream();
                    }
                    if (error.code() == kUnsupported && options_.delivery != Delivery::Push)
                    {
                        // An event type can list push on a server whose
                        // transport cannot carry it.
                        set_mode(Delivery::Poll);
                        return false;
                    }
                    throw;
                }
                catch (const fastmcpp::TransportError& error)
                {
                    // A cut-off stream is worth reopening.
                    reason = error.what();
                }
            }
            else if (went_quiet_)
                reason = "went quiet";
            else
            {
                ended_ = true; // The server closed the stream gracefully.
                return false;
            }

            const auto lived = last_frame_at_ - opened_at_;
            if (progressed_ || lived >= kHealthyStream)
                reconnects_ = 0;
            if (reconnects_ >= kMaxReconnects)
                std::rethrow_exception(failure
                                           ? failure
                                           : std::make_exception_ptr(fastmcpp::TransportError(
                                                 "Event stream for '" + name_ + "' " + reason)));
            const auto delay = reconnect_delay(reconnects_);
            ++reconnects_;
            std::unique_lock<std::mutex> lock(state_->mutex);
            if (state_->cv.wait_for(lock, delay, [&] { return state_->closed; }))
                return false;
        }
        return open_stream();
    }

    static std::chrono::milliseconds reconnect_delay(int attempt)
    {
        static thread_local std::mt19937 rng{std::random_device{}()};
        std::uniform_real_distribution<double> jitter(0.5, 1.0);
        return std::chrono::milliseconds(
            static_cast<long long>(1000.0 * (1 << attempt) * jitter(rng)));
    }

    bool open_stream()
    {
        driver_started_ = true;
        stream_ended_ = false;
        went_quiet_ = false;
        progressed_ = false;
        quiet_limit_ = kActivationTimeout;
        opened_from_ = cursor();
        opened_at_ = last_frame_at_ = std::chrono::steady_clock::now();
        auto cancel = std::make_shared<StreamCancel>();
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->closed)
                return false;
            state_->frames.clear();
            state_->stream_done = false;
            state_->failure = nullptr;
            state_->overflowed = false;
            state_->cancel = cancel;
        }
        static std::atomic<std::uint64_t> stream_ids{1};
        const Json id = "events-" + std::to_string(stream_ids.fetch_add(1));
        Json payload = {{"name", name_}};
        if (!arguments_.is_null())
            payload["arguments"] = arguments_;
        if (opened_from_)
            payload["cursor"] = *opened_from_;
        if (options_.max_age_ms)
            payload["maxAgeMs"] = *options_.max_age_ms;
        if (auto meta = telemetry::inject_trace_context(std::nullopt))
            payload["_meta"] = *meta;
        auto headers = detail::routing_headers(client_, name_, arguments_);
        auto state = state_;
        Client* client = &client_;
        driver_ = std::thread(
            [state, client, payload, id, headers, cancel]()
            {
                try
                {
                    RequestHeaderScope scope(headers);
                    client->stream(
                        "events/stream", payload, id,
                        [&](const Json& message)
                        {
                            if (message.contains("id"))
                            {
                                if (message["id"] != id)
                                    return true;
                                if (message.contains("error") && message["error"].is_object())
                                {
                                    const auto& error = message["error"];
                                    throw fastmcpp::RpcError(
                                        "JSON-RPC error: " +
                                            (error.contains("message") &&
                                                     error["message"].is_string()
                                                 ? error["message"].get<std::string>()
                                                 : std::string()),
                                        error.contains("code") && error["code"].is_number_integer()
                                            ? error["code"].get<int>()
                                            : 0,
                                        error.contains("data") ? error["data"] : Json());
                                }
                                return false; // the closing result
                            }
                            if (!message.contains("method") || !message["method"].is_string() ||
                                !message.contains("params") || !message["params"].is_object())
                                return true;
                            const std::string method = message["method"].get<std::string>();
                            static const std::string prefix = "notifications/events/";
                            if (method.rfind(prefix, 0) != 0)
                                return true;
                            const Json& params = message["params"];
                            if (!params.contains("_meta") || !params["_meta"].is_object())
                                return true;
                            auto sid = params["_meta"].find(mcp::kSubscriptionIdMetaKey);
                            if (sid == params["_meta"].end() || *sid != id)
                                return true;
                            std::lock_guard<std::mutex> lock(state->mutex);
                            if (state->frames.size() >= kMaxPendingFrames)
                            {
                                state->overflowed = true;
                                return false;
                            }
                            state->frames.push_back({method.substr(prefix.size()), params});
                            state->cv.notify_all();
                            return true;
                        },
                        *cancel);
                }
                catch (...)
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (!cancel->cancelled())
                        state->failure = std::current_exception();
                }
                std::lock_guard<std::mutex> lock(state->mutex);
                state->stream_done = true;
                state->cv.notify_all();
            });
        return true;
    }

    Client& client_;
    std::string name_;
    Json arguments_;
    SubscribeOptions options_;
    std::shared_ptr<State> state_;
    Delivery mode_{Delivery::Auto};

    std::list<std::string> seen_;
    std::unordered_set<std::string> seen_set_;

    // poll
    std::deque<EventOccurrence> ready_;
    std::optional<std::string> batch_cursor_;
    std::chrono::steady_clock::time_point next_poll_at_{};

    // push
    std::thread driver_;
    bool driver_started_{false};
    bool stream_ended_{false};
    bool went_quiet_{false};
    bool progressed_{false};
    bool relisted_{false};
    bool ended_{false};
    int reconnects_{0};
    std::chrono::milliseconds quiet_limit_{kActivationTimeout};
    std::optional<std::string> opened_from_;
    std::chrono::steady_clock::time_point opened_at_{};
    std::chrono::steady_clock::time_point last_frame_at_{};
};

} // namespace fastmcpp::client::events
