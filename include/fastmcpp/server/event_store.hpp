#pragma once
/// @file server/event_store.hpp
/// @brief Resumable Streamable HTTP response streams (SSE polling).
/// @details With an event store, a Streamable HTTP server stores every message
///          it sends on a request's SSE stream under an event id. A client
///          (protocol 2025-11-25 or later) that loses the stream reconnects with
///          `GET` and `Last-Event-ID`, and the server replays what followed.

#include "fastmcpp/client/auth.hpp"
#include "fastmcpp/types.hpp"

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace fastmcpp::server
{

/// One stored message and the id the client resumes after.
struct EventMessage
{
    Json message;
    std::string event_id;
};

using EventCallback = std::function<void(const EventMessage&)>;

/// Storage for resumable streams.
class EventStoreBase
{
  public:
    virtual ~EventStoreBase() = default;

    /// Store @p message (nullopt for a stream's priming event) on @p stream_id
    /// and return its new event id.
    virtual std::string store_event(const std::string& stream_id,
                                    const std::optional<Json>& message) = 0;

    /// Send every message stored on @p last_event_id's stream after it, in
    /// order, and return that stream's id; nullopt when the id is unknown.
    virtual std::optional<std::string> replay_events_after(const std::string& last_event_id,
                                                           const EventCallback& send) = 0;
};

/// An event store over a KeyValueStore (in memory by default): event entries
/// in collection `fastmcp_events`, each stream's ordered ids in
/// `fastmcp_streams`. A stream keeps its last @p max_events_per_stream events;
/// entries expire after @p ttl (nullopt keeps them).
class EventStore : public EventStoreBase
{
  public:
    explicit EventStore(std::shared_ptr<client::auth::KeyValueStore> storage = nullptr,
                        int max_events_per_stream = 100,
                        std::optional<std::chrono::seconds> ttl = std::chrono::seconds(3600));

    std::string store_event(const std::string& stream_id,
                            const std::optional<Json>& message) override;
    std::optional<std::string> replay_events_after(const std::string& last_event_id,
                                                   const EventCallback& send) override;

  private:
    std::shared_ptr<client::auth::KeyValueStore> storage_;
    int max_events_per_stream_;
    std::optional<std::chrono::seconds> ttl_;
    std::array<std::mutex, 64> stream_locks_;
};

/// Confines @p inner to one transport session: stream ids are prefixed with
/// the session, and a Last-Event-ID from another session replays nothing.
class SessionScopedEventStore : public EventStoreBase
{
  public:
    SessionScopedEventStore(std::shared_ptr<EventStoreBase> inner, const std::string& session_id);

    std::string store_event(const std::string& stream_id,
                            const std::optional<Json>& message) override;
    std::optional<std::string> replay_events_after(const std::string& last_event_id,
                                                   const EventCallback& send) override;

  private:
    std::shared_ptr<EventStoreBase> inner_;
    std::string prefix_;
};

} // namespace fastmcpp::server
