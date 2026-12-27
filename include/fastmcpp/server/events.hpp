#pragma once
/// @file server/events.hpp
/// @brief The MCP Events extension (SEP-3415): typed event streams a client
///        polls (`events/poll`) or holds open (`events/stream`).
/// @details Experimental, served on the 2026-07-28 era only. Each event type
///          has a payload schema, optional subscription arguments, and events
///          from one of two sources: emit(), kept in an EventLog that poll and
///          push read from, or a reader that serves an upstream's history from
///          a cursor. `events/poll` answers each request on its own, so the
///          server keeps no subscription state; `events/stream` holds the
///          request open and sends events as they arrive.
///
/// @code
/// auto events = std::make_shared<fastmcpp::server::EventsExtension>();
/// app.add_extension(events);
///
/// fastmcpp::server::EventType build;
/// build.name = "build.finished";
/// build.description = "A CI build finished.";
/// build.payload_schema = fastmcpp::server::OrderedJson{{"type", "object"},
///                         {"properties", {{"repo", {{"type", "string"}}},
///                                         {"status", {{"type", "string"}}}}},
///                         {"required", {"repo", "status"}}};
/// build.input_schema = fastmcpp::server::OrderedJson{{"type", "object"},
///                       {"properties", {{"repo", {{"anyOf", {{{"type", "string"}},
///                                                            {{"type", "null"}}}}},
///                                                 {"default", nullptr}}}}},
///                       {"additionalProperties", false}};
/// build.for_subscription = [](const Json& data, const Json& args) -> std::optional<Json>
/// {
///     if (!args["repo"].is_null() && data["repo"] != args["repo"])
///         return std::nullopt;
///     return data;
/// };
/// events->add_event(build);
/// events->emit("build.finished", {{"repo", "api"}, {"status", "passed"}});
/// @endcode

#include "fastmcpp/server/extension.hpp"
#include "fastmcpp/types.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fastmcpp::server
{

inline constexpr const char* kEventsExtensionId = "io.modelcontextprotocol/events";

/// JSON whose object members keep their order. Event schemas use it so that
/// subscription arguments are checked, and the first error reported, in the
/// order the schema declares them.
using OrderedJson = nlohmann::ordered_json;

/// Error codes SEP-3415 allocates.
inline constexpr int kEventsNotFound = -32023;
inline constexpr int kEventsForbidden = -32024;
inline constexpr int kEventsResourceExhausted = -32025;
inline constexpr int kEventsUnsupported = -32026;
inline constexpr int kCallbackEndpointError = -32027;

using WebhookHeaders = std::map<std::string, std::string>;
struct WebhookVerificationError : std::invalid_argument
{
    using std::invalid_argument::invalid_argument;
};
std::string new_webhook_secret();
WebhookHeaders signed_headers(const std::string& secret, const std::string& message_id,
                              const std::string& subscription_id, const std::string& body);
Json verify_webhook(const std::vector<std::string>& secrets, const WebhookHeaders& headers,
                    const std::string& body, int tolerance = 300);
Json verify_webhook(const std::string& secret, const WebhookHeaders& headers,
                    const std::string& body, int tolerance = 300);

struct WebhookDelivery
{
    bool sender = true;
    std::chrono::milliseconds min_ttl{60000}, max_ttl{3600000}, interval{5000},
        retry_window{600000};
    double timeout = 5.0;
    std::optional<std::size_t> max_subscriptions_per_client = 100;
    std::optional<std::size_t> max_verifications_per_host = 30;
    /// An application-supplied transport owns HTTPS verification, address
    /// checks, DNS pinning, timeouts and rejection of redirects.
    using Post = std::function<std::pair<int, std::string>(
        const std::string& url, const WebhookHeaders& headers, const std::string& body)>;
    Post post;
};

class SourceLog
{
  public:
    virtual ~SourceLog() = default;
    virtual std::optional<std::string> source_position(const std::string& name) = 0;
    virtual void save_source_position(const std::string& name, const std::string& position) = 0;
    virtual bool hold_source(const std::string& name, const std::string& holder,
                             std::chrono::milliseconds lease) = 0;
};

/// Long-running sources must return when stop_requested() becomes true.
struct EventFeed
{
    std::string name;
    std::optional<std::string> position;
    std::function<bool()> stop_requested;
    /// Wait until cancellation (true) or timeout (false).
    std::function<bool(std::chrono::milliseconds)> wait;
    void save_position(const std::string& value);

  private:
    friend class EventsExtension;
    SourceLog* log_ = nullptr;
};
using EventSource = std::function<void(EventFeed&)>;

/// One occurrence of an event, as emitted or as a reader reports it.
///
/// Set `event_id` to the upstream's stable identifier whenever it has one:
/// clients deduplicate on it, and a generated id differs on every poll.
struct Event
{
    Json data = Json::object();
    std::optional<std::string> event_id;
    /// Seconds since the Unix epoch, UTC.
    std::optional<double> timestamp;
    std::optional<Json> meta;
};

/// What a reader returns for one poll.
///
/// `cursor` is the position after `events`, handed back on the next poll;
/// leave it unset for an event type with no replay.
struct EventBatch
{
    std::vector<Event> events;
    std::optional<std::string> cursor;
    bool truncated{false};
    bool has_more{false};
    std::optional<int> next_poll_ms;
};

/// One `events/poll` (or stream read), as a reader receives it. A cursor of
/// nullopt means "start from now": return no events and the current position.
struct EventPoll
{
    /// Validated subscription arguments, defaults filled.
    Json arguments = Json::object();
    std::optional<std::string> cursor;
    std::optional<long long> max_age_ms;
    std::optional<long long> max_events;
};

/// Reads one poll's events from an upstream. Throw fastmcpp::McpError to
/// answer with a protocol error (NotFound, Forbidden and Unsupported end a
/// push subscription).
using EventReader = std::function<EventBatch(const EventPoll&)>;

/// An event type a server offers.
struct EventType
{
    std::string name;
    std::optional<std::string> description;
    /// JSON Schema of an event's data. Emitted data is validated against it
    /// (pydantic's lax coercions, defaults filled), as is every event a reader
    /// returns.
    OrderedJson payload_schema = OrderedJson::object();
    /// JSON Schema of the subscription arguments: an object schema whose
    /// properties are the arguments (give optional ones a default). Arguments
    /// are validated against it as a function call is, so an undeclared
    /// argument is rejected. Without it no arguments are accepted.
    std::optional<OrderedJson> input_schema;
    /// Decides per subscription and per event what the subscription receives
    /// of it: the data as is, a changed copy, or nullopt to skip it. Receives
    /// the validated arguments.
    std::function<std::optional<Json>(const Json& data, const Json& arguments)> for_subscription;
    /// Optional `_meta` for the listing.
    std::optional<Json> meta;
};

/// One read from a log, in order.
///
/// Each entry comes with the cursor just after it. `start` is the cursor just
/// before the first entry, `cursor` the one after the last. `truncated` means
/// the log could not start where it was asked to; `more` that the read
/// stopped at the count with entries left.
struct LogRead
{
    std::vector<std::pair<std::string, Event>> entries;
    std::string start;
    std::string cursor;
    bool truncated{false};
    bool more{false};
};

/// An ordered, bounded log of emitted events, one per event type name.
/// Implement it to keep emitted events somewhere else. A cursor is an opaque
/// string the log hands out; a client returns it on its next poll.
class EventLog
{
  public:
    virtual ~EventLog() = default;
    /// The cursor after everything logged for @p name so far.
    virtual std::string head(const std::string& name) = 0;
    /// Add an event to the end of @p name's log.
    virtual void append(const std::string& name, const Event& event) = 0;
    /// Up to @p count events logged for @p name after @p cursor.
    virtual LogRead read(const std::string& name, const std::string& cursor, std::size_t count) = 0;
    /// Wait up to @p timeout for an event after @p cursor; whether one arrived.
    /// A nullopt cursor waits for the next one.
    virtual bool wait(const std::string& name, const std::optional<std::string>& cursor,
                      std::chrono::milliseconds timeout) = 0;
};

/// Keeps the last `max_events` events per type in this process. Cursors are
/// scoped to the process: after a restart a client's old cursor is answered
/// from the start of the buffer with `truncated`.
class InMemoryEventLog : public EventLog, public SourceLog
{
  public:
    /// @throws std::invalid_argument when @p max_events is 0.
    explicit InMemoryEventLog(std::size_t max_events = 1000);
    ~InMemoryEventLog() override;
    std::optional<std::string> source_position(const std::string& name) override;
    void save_source_position(const std::string& name, const std::string& position) override;
    bool hold_source(const std::string& name, const std::string& holder,
                     std::chrono::milliseconds lease) override;

    std::string head(const std::string& name) override;
    void append(const std::string& name, const Event& event) override;
    LogRead read(const std::string& name, const std::string& cursor, std::size_t count) override;
    bool wait(const std::string& name, const std::optional<std::string>& cursor,
              std::chrono::milliseconds timeout) override;

    std::size_t max_events() const
    {
        return max_events_;
    }

  private:
    struct Buffer;
    Buffer& buffer(const std::string& name);

    std::size_t max_events_;
    std::mutex mutex_;
    std::map<std::string, std::unique_ptr<Buffer>> buffers_;
    std::map<std::string, std::string> positions_;
    std::map<std::string, std::pair<std::string, std::chrono::steady_clock::time_point>> leases_;
};

/// Serves event types over SEP-3415 poll and push delivery.
class EventsExtension : public ServerExtension
{
  public:
    struct Options
    {
        /// How long clients wait between polls, and how often a push stream
        /// re-runs a reader.
        int poll_interval_ms = 30000;
        /// Whether to offer `events/stream`.
        bool push = true;
        /// How many emitted events per type the default log keeps.
        std::size_t emit_buffer = 1000;
        /// Where emitted events are kept; an InMemoryEventLog by default.
        std::shared_ptr<EventLog> log;
        bool sources = true;
        std::optional<WebhookDelivery> webhooks;
    };

    EventsExtension();
    explicit EventsExtension(Options options);
    ~EventsExtension() override;
    void add_source(std::string name, EventSource source);
    void start_workers();
    void stop_workers();
    /// Start sources explicitly, even on a server configured with sources=false.
    /// The caller stops the worker with stop_workers().
    void run_sources();
    void deliver_webhooks();

    std::string identifier() const override
    {
        return kEventsExtensionId;
    }

    std::vector<MethodBinding> methods() override;

    /// Declare an event type.
    /// @throws std::invalid_argument for an empty or repeated name, or an
    ///         input schema with an invalid `x-mcp-header`.
    void add_event(EventType type);

    /// Serve @p name's events from an upstream's history instead of emit().
    /// Arguments are validated before the reader runs; every event it returns
    /// is checked against the payload schema and passed through
    /// for_subscription.
    /// @throws std::invalid_argument for an unknown type or a second reader.
    void set_reader(const std::string& name, EventReader reader);

    /// Record that an event happened. @p data is validated against the
    /// payload schema; open push streams for the type wake at once.
    /// @throws std::invalid_argument for an unknown type, a type with a
    ///         reader, or data that does not match the payload schema.
    void emit(const std::string& name, const Json& data,
              std::optional<std::string> event_id = std::nullopt,
              std::optional<double> timestamp = std::nullopt,
              std::optional<Json> meta = std::nullopt);

    const std::shared_ptr<EventLog>& log() const
    {
        return options_.log;
    }

    const Options& options() const
    {
        return options_;
    }

    /// The event types, sorted by name, as `events/list` lists them.
    Json descriptors() const;

    /// Run one poll as `events/poll` does (arguments validated first).
    /// @throws fastmcpp::McpError as the method would answer.
    EventBatch poll(const std::string& name, const EventPoll& poll);

  private:
    struct Workers;
    std::unique_ptr<Workers> workers_;
    void launch(bool standalone);
    Json handle_webhook(const ExtensionRequest& request, bool remove);
    struct Registration;
    struct StreamState;
    class Stream;

    Json handle_list(const ExtensionRequest& request);
    Json handle_poll(const ExtensionRequest& request);
    Json handle_stream(const ExtensionRequest& request);
    std::shared_ptr<Registration> subscription(const ExtensionRequest& request,
                                               const std::string& name, const Json& arguments);
    std::shared_ptr<Registration> find(const std::string& name) const;

    Options options_;
    mutable std::mutex mutex_;
    std::map<std::string, std::shared_ptr<Registration>> registrations_;
};

} // namespace fastmcpp::server
