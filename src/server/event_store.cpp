#include "fastmcpp/server/event_store.hpp"

#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/util/crypto.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <vector>

namespace fastmcpp::server
{

namespace
{
constexpr const char* kEventsCollection = "fastmcp_events";
constexpr const char* kStreamsCollection = "fastmcp_streams";

std::string uuid4()
{
    auto b = util::crypto::random_bytes(16);
    b[6] = static_cast<std::uint8_t>((b[6] & 0x0F) | 0x40);
    b[8] = static_cast<std::uint8_t>((b[8] & 0x3F) | 0x80);
    char out[37];
    std::snprintf(out, sizeof(out),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0],
                  b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13],
                  b[14], b[15]);
    return out;
}

} // namespace

EventStore::EventStore(std::shared_ptr<client::auth::KeyValueStore> storage,
                       int max_events_per_stream, std::optional<std::chrono::seconds> ttl)
    : storage_(storage ? std::move(storage) : std::make_shared<client::auth::MemoryStore>()),
      max_events_per_stream_(max_events_per_stream), ttl_(ttl)
{
    if (max_events_per_stream < 1)
        throw std::invalid_argument("max_events_per_stream must be at least 1");
}

std::string EventStore::store_event(const std::string& stream_id,
                                    const std::optional<Json>& message)
{
    const std::string event_id = uuid4();
    Json entry = {{"event_id", event_id},
                  {"stream_id", stream_id},
                  {"message", message ? *message : Json(nullptr)}};
    storage_->put(kEventsCollection, event_id, entry, ttl_);

    // One stream receives events from more than one thread (the request's own
    // reply and the notifications it sends), so its id list is updated under a
    // lock; unrelated streams contend only when their ids share a stripe.
    std::lock_guard<std::mutex> lock(
        stream_locks_[std::hash<std::string>{}(stream_id) % stream_locks_.size()]);
    std::vector<std::string> ids;
    if (auto stored = storage_->get(kStreamsCollection, stream_id))
        if (stored->contains("event_ids") && (*stored)["event_ids"].is_array())
            for (const auto& id : (*stored)["event_ids"])
                if (id.is_string())
                    ids.push_back(id.get<std::string>());
    ids.push_back(event_id);
    if (ids.size() > static_cast<std::size_t>(max_events_per_stream_))
    {
        const std::size_t drop = ids.size() - static_cast<std::size_t>(max_events_per_stream_);
        for (std::size_t i = 0; i < drop; ++i)
            storage_->remove(kEventsCollection, ids[i]);
        ids.erase(ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(drop));
    }
    storage_->put(kStreamsCollection, stream_id, Json{{"event_ids", ids}}, ttl_);
    return event_id;
}

std::optional<std::string> EventStore::replay_events_after(const std::string& last_event_id,
                                                           const EventCallback& send)
{
    auto entry = storage_->get(kEventsCollection, last_event_id);
    if (!entry || !entry->contains("stream_id") || !(*entry)["stream_id"].is_string())
        return std::nullopt;
    const std::string stream_id = (*entry)["stream_id"].get<std::string>();
    auto stream = storage_->get(kStreamsCollection, stream_id);
    if (!stream || !stream->contains("event_ids") || !(*stream)["event_ids"].is_array())
        return std::nullopt;

    const auto& ids = (*stream)["event_ids"];
    auto it = std::find(ids.begin(), ids.end(), Json(last_event_id));
    if (it == ids.end())
        return std::nullopt;
    for (++it; it != ids.end(); ++it)
    {
        if (!it->is_string())
            continue;
        const std::string id = it->get<std::string>();
        auto event = storage_->get(kEventsCollection, id);
        if (event && event->contains("message") && !(*event)["message"].is_null())
            send(EventMessage{(*event)["message"], id});
    }
    return stream_id;
}

SessionScopedEventStore::SessionScopedEventStore(std::shared_ptr<EventStoreBase> inner,
                                                 const std::string& session_id)
    : inner_(std::move(inner)), prefix_(std::to_string(session_id.size()) + ":" + session_id + ":")
{
}

std::string SessionScopedEventStore::store_event(const std::string& stream_id,
                                                 const std::optional<Json>& message)
{
    return inner_->store_event(prefix_ + stream_id, message);
}

std::optional<std::string>
SessionScopedEventStore::replay_events_after(const std::string& last_event_id,
                                             const EventCallback& send)
{
    std::vector<EventMessage> replayed;
    auto scoped = inner_->replay_events_after(last_event_id, [&replayed](const EventMessage& e)
                                              { replayed.push_back(e); });
    if (!scoped || scoped->rfind(prefix_, 0) != 0)
        return std::nullopt;
    for (const auto& event : replayed)
        send(event);
    return scoped->substr(prefix_.size());
}

} // namespace fastmcpp::server
