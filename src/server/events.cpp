#include "fastmcpp/server/events.hpp"

#include "../internal/pyjson.hpp"
#include "../internal/pylax.hpp"
#include "../internal/pyurl.hpp"
#include "event_time.hpp"
#include "fastmcpp/app.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/mcp/envelope.hpp"
#include "fastmcpp/mcp/subscriptions.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/server/auth_context.hpp"
#include "fastmcpp/server/request_scope.hpp"
#include "fastmcpp/server/subscriptions.hpp"
#ifdef FASTMCPP_HAS_SERVER_AUTH
#include "ssrf_detail.hpp"
#endif
#include "fastmcpp/util/crypto.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <variant>

namespace fastmcpp::server
{

namespace pylax = internal::pylax;
namespace pyjson = internal::pyjson;

namespace
{

// How many logged events one poll reads at a time while it filters.
constexpr std::size_t kReadChunk = 500;
constexpr int kMinHeartbeatMs = 1000;
constexpr int kMaxHeartbeatMs = 60000;
constexpr int kDefaultHeartbeatMs = 30000;
// Frames a push stream holds for a consumer that has not read them yet.
constexpr std::size_t kMaxQueuedFrames = 256;
// The longest a push stream's producer blocks before checking for shutdown.
constexpr std::chrono::milliseconds kWaitSlice{100};

McpError invalid_params()
{
    return McpError(mcp::kInvalidParams, "Invalid request parameters", "");
}

McpError internal_server_error()
{
    return McpError(mcp::kInternalError, "Internal server error");
}

// A reader's event that does not match the payload schema. Not an McpError: a
// poll answers it as invalid params, a push stream as an internal error.
struct PayloadInvalid : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

std::string hex(const util::crypto::Bytes& bytes)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (std::uint8_t b : bytes)
    {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0F]);
    }
    return out;
}

std::string uuid4_hex()
{
    auto bytes = util::crypto::random_bytes(16);
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3F) | 0x80);
    return hex(bytes);
}

double now_seconds()
{
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    return static_cast<double>(us) / 1e6;
}

using event_detail::isoformat_utc;

Json plain(const OrderedJson& value)
{
    return Json::parse(value.dump());
}

std::string first_error(const std::vector<pyjson::LineError>& errors)
{
    const auto& first = errors.front();
    return first.loc.empty() ? first.msg : first.loc + ": " + first.msg;
}

// fastmcp's list cursor: urlsafe base64 of json.dumps({"o": offset}).
std::string encode_list_cursor(std::size_t offset)
{
    const std::string text = "{\"o\": " + std::to_string(offset) + "}";
    std::string out = util::crypto::base64url_encode(util::crypto::Bytes(text.begin(), text.end()));
    while (out.size() % 4 != 0)
        out.push_back('=');
    return out;
}

// The offset a list cursor names; nullopt for a cursor the server did not
// produce. An offset past every page is SIZE_MAX.
std::optional<std::size_t> decode_list_cursor(const std::string& cursor)
{
    try
    {
        const auto data = pyjson::loads(pyjson::urlsafe_b64decode(cursor));
        if (!data.is_object() || !data.contains("o"))
            return std::nullopt;
        const auto& offset = data["o"];
        if (!pyjson::is_int(offset))
            return std::nullopt;
        if (offset.is_binary())
        {
            const auto& digits = offset.get_binary();
            if (!digits.empty() && digits.front() == '-')
                return std::nullopt;
            return std::numeric_limits<std::size_t>::max();
        }
        if (offset.is_number_unsigned())
            return static_cast<std::size_t>(offset.get<std::uint64_t>());
        if (offset.get<std::int64_t>() < 0)
            return std::nullopt;
        return static_cast<std::size_t>(offset.get<std::int64_t>());
    }
    catch (const std::exception&)
    {
        return std::nullopt;
    }
}

// A lax integer request parameter, read by its wire alias or field name.
std::optional<long long> int_param(const Json& params, const char* alias, const char* field,
                                   long long minimum)
{
    const Json* value = nullptr;
    if (params.contains(alias))
        value = &params[alias];
    else if (params.contains(field))
        value = &params[field];
    if (value == nullptr || value->is_null())
        return std::nullopt;
    auto validated = pylax::validate_int(*value);
    if (std::holds_alternative<pylax::Issue>(validated))
        throw invalid_params();
    const auto& n = std::get<pylax::OJ>(validated);
    long long out = 0;
    if (n.is_binary())
    {
        const auto& digits = n.get_binary();
        if (!digits.empty() && digits.front() == '-')
            throw invalid_params();
        out = std::numeric_limits<long long>::max();
    }
    else if (n.is_number_unsigned())
    {
        const auto u = n.get<std::uint64_t>();
        out = u > static_cast<std::uint64_t>(std::numeric_limits<long long>::max())
                  ? std::numeric_limits<long long>::max()
                  : static_cast<long long>(u);
    }
    else
    {
        out = n.get<long long>();
    }
    if (out < minimum)
        throw invalid_params();
    return out;
}

std::optional<std::string> string_param(const Json& params, const char* key)
{
    if (!params.contains(key) || params[key].is_null())
        return std::nullopt;
    if (!params[key].is_string())
        throw invalid_params();
    return params[key].get<std::string>();
}

struct SubscribeParams
{
    std::string name;
    Json arguments = Json::object();
    std::optional<std::string> cursor;
    std::optional<long long> max_age_ms;
    std::optional<long long> max_events;
    std::optional<long long> heartbeat_ms;
};

SubscribeParams subscribe_params(const Json& params, bool stream)
{
    if (!params.is_object() || !params.contains("name") || !params["name"].is_string())
        throw invalid_params();
    SubscribeParams out;
    out.name = params["name"].get<std::string>();
    if (params.contains("arguments") && !params["arguments"].is_null())
    {
        if (!params["arguments"].is_object())
            throw invalid_params();
        out.arguments = params["arguments"];
    }
    out.cursor = string_param(params, "cursor");
    out.max_age_ms = int_param(params, "maxAgeMs", "max_age_ms", 0);
    if (stream)
        out.heartbeat_ms = int_param(params, "heartbeatMs", "heartbeat_ms", 1);
    else
        out.max_events = int_param(params, "maxEvents", "max_events", 1);
    return out;
}

Json error_payload(const McpError& error)
{
    Json out = {{"code", error.code()}, {"message", error.what()}};
    if (!error.data().is_null())
        out["data"] = error.data();
    return out;
}

bool is_terminal(int code)
{
    return code == kEventsNotFound || code == kEventsForbidden || code == kEventsUnsupported;
}

Json occurrence(const std::string& name, const Event& event)
{
    Json out = {
        {"eventId", event.event_id && !event.event_id->empty() ? *event.event_id : uuid4_hex()},
        {"name", name},
        {"timestamp", isoformat_utc(event.timestamp ? *event.timestamp : now_seconds())},
        {"data", event.data}};
    if (event.meta && !event.meta->is_null())
        out["_meta"] = *event.meta;
    return out;
}

Json server_info_of(const FastMCP& app)
{
    Json info = {{"name", app.name()}, {"version", app.version()}};
    if (app.website_url())
        info["websiteUrl"] = *app.website_url();
    if (app.icons())
    {
        Json icons = Json::array();
        for (const auto& icon : *app.icons())
        {
            Json j;
            to_json(j, icon);
            icons.push_back(std::move(j));
        }
        info["icons"] = std::move(icons);
    }
    return info;
}

} // namespace

// ---------------------------------------------------------------------------
// InMemoryEventLog
// ---------------------------------------------------------------------------

struct InMemoryEventLog::Buffer
{
    std::string epoch;
    std::deque<std::pair<std::uint64_t, Event>> entries;
    std::uint64_t next{0};
    std::condition_variable changed;

    std::string at(std::uint64_t position) const
    {
        return epoch + "-" + std::to_string(position);
    }
};

InMemoryEventLog::InMemoryEventLog(std::size_t max_events) : max_events_(max_events)
{
    if (max_events < 1)
        throw std::invalid_argument("max_events must be at least 1");
}

InMemoryEventLog::~InMemoryEventLog() = default;

InMemoryEventLog::Buffer& InMemoryEventLog::buffer(const std::string& name)
{
    auto it = buffers_.find(name);
    if (it == buffers_.end())
    {
        auto created = std::make_unique<Buffer>();
        created->epoch = hex(util::crypto::random_bytes(6));
        it = buffers_.emplace(name, std::move(created)).first;
    }
    return *it->second;
}

std::string InMemoryEventLog::head(const std::string& name)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Buffer& b = buffer(name);
    return b.at(b.next);
}

void InMemoryEventLog::append(const std::string& name, const Event& event)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Buffer& b = buffer(name);
    b.entries.emplace_back(b.next, event);
    while (b.entries.size() > max_events_)
        b.entries.pop_front();
    ++b.next;
    b.changed.notify_all();
}

LogRead InMemoryEventLog::read(const std::string& name, const std::string& cursor,
                               std::size_t count)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Buffer& b = buffer(name);
    const std::uint64_t oldest = b.entries.empty() ? b.next : b.entries.front().first;

    // A cursor from another process (a restart, another replica) says nothing
    // about this buffer: replay what it has, as a gap.
    std::uint64_t start = oldest;
    bool truncated = true;
    const auto dash = cursor.rfind('-');
    const std::string epoch = dash == std::string::npos ? std::string() : cursor.substr(0, dash);
    const std::string raw = dash == std::string::npos ? cursor : cursor.substr(dash + 1);
    const bool digits = !raw.empty() && std::all_of(raw.begin(), raw.end(),
                                                    [](char c) { return c >= '0' && c <= '9'; });
    if (epoch == b.epoch && digits)
    {
        const auto nz = raw.find_first_not_of('0');
        const std::string trimmed = nz == std::string::npos ? "0" : raw.substr(nz);
        const bool beyond = trimmed.size() > 19 || std::stoull(trimmed) > b.next;
        const std::uint64_t asked = beyond ? b.next + 1 : std::stoull(trimmed);
        if (asked > b.next)
            start = b.next;
        else if (asked < oldest)
            start = oldest;
        else
        {
            start = asked;
            truncated = false;
        }
    }

    LogRead out;
    out.truncated = truncated;
    out.start = b.at(start);
    std::size_t after = 0;
    std::uint64_t end = start;
    for (const auto& [position, event] : b.entries)
    {
        if (position < start)
            continue;
        ++after;
        if (out.entries.size() < count)
        {
            out.entries.emplace_back(b.at(position + 1), event);
            end = position + 1;
        }
    }
    out.cursor = b.at(end);
    out.more = after > count;
    return out;
}

bool InMemoryEventLog::wait(const std::string& name, const std::optional<std::string>& cursor,
                            std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock(mutex_);
    Buffer& b = buffer(name);
    const std::uint64_t seen = b.next;
    if (cursor && *cursor != b.at(b.next))
        return true;
    return b.changed.wait_for(lock, timeout, [&] { return b.next != seen; });
}

// ---------------------------------------------------------------------------
// Registration: one event type and where its events come from
// ---------------------------------------------------------------------------

struct EventsExtension::Registration
{
    EventType type;
    std::shared_ptr<EventLog> log;

    mutable std::mutex mutex;
    std::shared_ptr<const EventReader> reader;

    std::shared_ptr<const EventReader> current_reader() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return reader;
    }

    Json descriptor(bool push) const
    {
        Json out = {{"name", type.name}};
        if (type.description)
            out["description"] = *type.description;
        out["delivery"] = push ? Json::array({"poll", "push"}) : Json::array({"poll"});
        if (type.input_schema)
            out["inputSchema"] = plain(*type.input_schema);
        out["payloadSchema"] = plain(type.payload_schema);
        if (type.meta && !type.meta->is_null())
            out["_meta"] = *type.meta;
        return out;
    }

    // Data validated against the payload schema the way a model is.
    std::optional<Json> as_payload(const Json& data, std::vector<pyjson::LineError>* errors) const
    {
        auto result = pylax::validate_object(type.payload_schema, data, pylax::SchemaMode::Model);
        if (auto* failed = std::get_if<std::vector<pyjson::LineError>>(&result))
        {
            if (errors != nullptr)
                *errors = std::move(*failed);
            return std::nullopt;
        }
        return std::get<Json>(std::move(result));
    }

    /// A subscription's arguments, validated and coerced for the hook.
    Json arguments(const Json& given) const
    {
        if (!type.for_subscription && type.input_schema &&
            type.input_schema->contains("properties") &&
            (*type.input_schema)["properties"].empty() && !given.empty())
        {
            std::string keys;
            for (const auto& [key, value] : given.items())
                keys += (keys.empty() ? "" : ", ") + key;
            throw McpError(mcp::kInvalidParams, type.name + " takes no arguments, got " + keys);
        }
        auto result = pylax::validate_object(*type.input_schema, given, pylax::SchemaMode::Call);
        if (auto* errors = std::get_if<std::vector<pyjson::LineError>>(&result))
            throw McpError(mcp::kInvalidParams,
                           "Invalid arguments for " + type.name + ": " + first_error(*errors));
        return std::get<Json>(std::move(result));
    }

    /// What a subscription with these validated arguments receives of @p event.
    std::optional<Event> deliver(const Event& event, const Json& arguments, bool validate) const
    {
        if (!type.for_subscription && !validate)
            return event;
        auto data = as_payload(event.data, nullptr);
        if (!data)
            throw PayloadInvalid("event data does not match the payload schema of " + type.name);
        Event out = event;
        if (!type.for_subscription)
        {
            out.data = std::move(*data);
            return out;
        }
        auto changed = type.for_subscription(*data, arguments);
        if (!changed)
            return std::nullopt;
        auto shaped = as_payload(*changed, nullptr);
        if (!shaped)
            throw std::runtime_error("for_subscription of " + type.name +
                                     " must return data matching the payload schema");
        out.data = std::move(*shaped);
        return out;
    }

    EventBatch poll(const EventPoll& poll) const
    {
        // Checked on the first poll too, which reads nothing.
        const Json args = arguments(poll.arguments);
        if (auto read = current_reader())
        {
            EventPoll forwarded = poll;
            forwarded.arguments = args;
            EventBatch batch = (*read)(forwarded);
            std::vector<Event> delivered;
            for (const auto& event : batch.events)
                if (auto e = deliver(event, args, true))
                    delivered.push_back(std::move(*e));
            batch.events = std::move(delivered);
            return batch;
        }
        EventBatch out;
        if (!poll.cursor)
        {
            out.cursor = log->head(type.name);
            return out;
        }
        std::optional<double> floor;
        if (poll.max_age_ms)
            floor = now_seconds() - static_cast<double>(*poll.max_age_ms) / 1000.0;
        std::string cursor = *poll.cursor;
        bool truncated = false;
        while (true)
        {
            LogRead read = log->read(type.name, cursor, kReadChunk);
            truncated = truncated || read.truncated;
            std::string before = read.start;
            for (auto& [after, event] : read.entries)
            {
                if (poll.max_events &&
                    static_cast<long long>(out.events.size()) >= *poll.max_events)
                {
                    // Resume at the first event this batch did not look at.
                    out.cursor = before;
                    out.has_more = true;
                    out.truncated = truncated;
                    return out;
                }
                before = after;
                if (floor && event.timestamp && *event.timestamp < *floor)
                {
                    truncated = true;
                    continue;
                }
                if (auto delivered = deliver(event, args, false))
                    out.events.push_back(std::move(*delivered));
            }
            if (read.more && read.cursor == cursor)
                throw std::runtime_error(
                    "Event log reported more events without advancing the cursor");
            cursor = read.cursor;
            if (!read.more)
            {
                out.cursor = cursor;
                out.truncated = truncated;
                return out;
            }
        }
    }

    /// Wait up to @p timeout for an emit after @p cursor.
    bool wait(const std::optional<std::string>& cursor, std::chrono::milliseconds timeout) const
    {
        if (current_reader())
        {
            // Nothing is emitted into a reader's type: wait out the interval.
            std::this_thread::sleep_for(timeout);
            return false;
        }
        return log->wait(type.name, cursor, timeout);
    }
};

// ---------------------------------------------------------------------------
// Push streams
// ---------------------------------------------------------------------------

struct EventsExtension::StreamState
{
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::pair<bool, Json>> frames; // (is_final, frame)
    bool stop{false};
    bool aborted{false};
    bool producer_done{false};
    bool finished{false};
    std::chrono::steady_clock::time_point last_sent = std::chrono::steady_clock::now();
};

class EventsExtension::Stream final : public ServerStream
{
  public:
    Stream(Json id, std::shared_ptr<const Registration> registration, Json arguments,
           EventBatch first, std::optional<std::string> cursor, int heartbeat_ms,
           int poll_interval_ms, Json server_info)
        : id_(std::move(id)), state_(std::make_shared<StreamState>())
    {
        meta_ = Json{{mcp::kSubscriptionIdMetaKey, id_}};
        Json final_meta = meta_;
        final_meta[mcp::kServerInfoMetaKey] = std::move(server_info);
        Json final_frame = {
            {"jsonrpc", "2.0"},
            {"id", id_},
            {"result", {{"_meta", std::move(final_meta)}, {"resultType", "complete"}}}};
        final_frame_ = final_frame;
        producer_ = std::thread(
            [state = state_, registration = std::move(registration),
             arguments = std::move(arguments), first = std::move(first), cursor = std::move(cursor),
             meta = meta_, final_frame = std::move(final_frame), heartbeat_ms,
             poll_interval_ms]() mutable
            {
                produce(*state, *registration, arguments, std::move(first), std::move(cursor), meta,
                        final_frame, heartbeat_ms, poll_interval_ms);
            });
    }

    ~Stream() override
    {
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->stop = true;
            state_->aborted = true;
        }
        state_->cv.notify_all();
        if (producer_.joinable())
            producer_.join();
    }

    const Json& subscription_id() const override
    {
        return id_;
    }

    Next next(Json& frame, std::chrono::milliseconds wait) override
    {
        std::unique_lock<std::mutex> lock(state_->mutex);
        if (state_->finished)
            return Next::Aborted;
        state_->cv.wait_for(
            lock, wait,
            [&] { return state_->aborted || !state_->frames.empty() || state_->producer_done; });
        if (state_->aborted)
        {
            state_->finished = true;
            return Next::Aborted;
        }
        if (!state_->frames.empty())
        {
            auto [is_final, f] = std::move(state_->frames.front());
            state_->frames.pop_front();
            state_->cv.notify_all();
            frame = std::move(f);
            if (is_final)
            {
                state_->finished = true;
                return Next::Final;
            }
            return Next::Event;
        }
        if (state_->producer_done)
        {
            state_->finished = true;
            frame = final_frame_;
            return Next::Final;
        }
        return Next::Timeout;
    }

    void close() override
    {
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->stop = true;
        }
        state_->cv.notify_all();
    }

    void abort() override
    {
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->stop = true;
            state_->aborted = true;
        }
        state_->cv.notify_all();
    }

  private:
    using Clock = std::chrono::steady_clock;

    // Queue a notification; false once the stream is stopping.
    static bool send(StreamState& state, const Json& meta, const std::string& kind, Json params,
                     const Json* event_meta = nullptr)
    {
        // An event's own `_meta` rides along, but the subscription ID is what
        // routes the frame, so it wins on a clash.
        Json frame_meta = meta;
        if (event_meta != nullptr && event_meta->is_object() && !event_meta->empty())
        {
            frame_meta = *event_meta;
            for (const auto& [key, value] : meta.items())
                frame_meta[key] = value;
        }
        params["_meta"] = std::move(frame_meta);
        Json frame = {{"jsonrpc", "2.0"},
                      {"method", "notifications/events/" + kind},
                      {"params", std::move(params)}};
        std::unique_lock<std::mutex> lock(state.mutex);
        state.cv.wait(lock, [&] { return state.stop || state.frames.size() < kMaxQueuedFrames; });
        if (state.stop)
            return false;
        state.frames.emplace_back(false, std::move(frame));
        state.last_sent = Clock::now();
        state.cv.notify_all();
        return true;
    }

    static bool stopping(StreamState& state)
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        return state.stop;
    }

    // Wait up to @p timeout for an emit, waking for shutdown.
    static bool wait_for_emit(StreamState& state, const Registration& registration,
                              const std::optional<std::string>& cursor,
                              std::chrono::milliseconds timeout)
    {
        const auto deadline = Clock::now() + timeout;
        while (!stopping(state))
        {
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            if (left.count() <= 0)
                return false;
            if (registration.wait(cursor, std::min(left, kWaitSlice)))
                return true;
        }
        return false;
    }

    static Json with_cursor(Json params, const std::optional<std::string>& cursor)
    {
        if (cursor)
            params["cursor"] = *cursor;
        return params;
    }

    static void produce(StreamState& state, const Registration& registration, const Json& arguments,
                        EventBatch batch, std::optional<std::string> cursor, const Json& meta,
                        const Json& final_frame, int heartbeat_ms, int poll_interval_ms)
    {
        const auto heartbeat = std::chrono::milliseconds(heartbeat_ms);
        auto finish = [&](bool with_final)
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (with_final && !state.aborted)
                state.frames.emplace_back(true, final_frame);
            state.producer_done = true;
            state.cv.notify_all();
        };
        try
        {
            if (!send(state, meta, "active",
                      with_cursor({{"truncated", batch.truncated}, {"heartbeatMs", heartbeat_ms}},
                                  cursor)))
                return finish(false);
            while (true)
            {
                std::this_thread::yield();
                for (std::size_t i = 0; i < batch.events.size(); ++i)
                {
                    Json occ = occurrence(registration.type.name, batch.events[i]);
                    Json event_meta = occ.contains("_meta") ? occ["_meta"] : Json();
                    occ.erase("_meta");
                    // Only the batch's cursor is known, so it rides the last
                    // event; earlier ones keep the position before the batch.
                    const auto& after = i + 1 == batch.events.size() ? batch.cursor : cursor;
                    if (!send(state, meta, "event", with_cursor(std::move(occ), after),
                              &event_meta))
                        return finish(false);
                }
                cursor = batch.cursor;
                if (!batch.has_more)
                {
                    const int interval_ms = batch.next_poll_ms.value_or(poll_interval_ms);
                    const auto deadline = Clock::now() + std::chrono::milliseconds(interval_ms);
                    while (!stopping(state))
                    {
                        const auto now = Clock::now();
                        if (deadline <= now)
                            break;
                        Clock::time_point last_sent;
                        {
                            std::lock_guard<std::mutex> lock(state.mutex);
                            last_sent = state.last_sent;
                        }
                        const auto until_heartbeat = last_sent + heartbeat - now;
                        if (until_heartbeat.count() <= 0)
                        {
                            if (!send(state, meta, "heartbeat",
                                      with_cursor(Json::object(), cursor)))
                                return finish(false);
                            continue;
                        }
                        const auto remaining = deadline - now;
                        const auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::min<Clock::duration>(remaining, until_heartbeat));
                        if (wait_for_emit(state, registration, cursor,
                                          std::max(wait, std::chrono::milliseconds(1))))
                            break;
                    }
                }
                if (stopping(state))
                    return finish(true);
                try
                {
                    EventPoll next;
                    next.arguments = arguments;
                    next.cursor = cursor;
                    batch = registration.poll(next);
                }
                catch (const McpError& error)
                {
                    const Json payload = error_payload(error);
                    if (is_terminal(error.code()))
                    {
                        send(state, meta, "terminated", Json{{"error", payload}});
                        return finish(true);
                    }
                    if (!send(state, meta, "error", Json{{"error", payload}}))
                        return finish(false);
                    batch = EventBatch{};
                    batch.cursor = cursor;
                }
                catch (const std::exception&)
                {
                    if (!send(
                            state, meta, "error",
                            Json{{"error",
                                  {{"code", mcp::kInternalError}, {"message", "Internal error"}}}}))
                        return finish(false);
                    batch = EventBatch{};
                    batch.cursor = cursor;
                }
                if (batch.truncated)
                {
                    // As on the first batch: a gap whose events are still to
                    // come keeps the position before them.
                    if (!send(state, meta, "active",
                              with_cursor({{"truncated", true}, {"heartbeatMs", heartbeat_ms}},
                                          batch.events.empty() ? batch.cursor : cursor)))
                        return finish(false);
                }
            }
        }
        catch (...)
        {
            finish(true);
        }
    }

    Json id_;
    Json meta_;
    Json final_frame_;
    std::shared_ptr<StreamState> state_;
    std::thread producer_;
};

// ---------------------------------------------------------------------------
// EventsExtension
// ---------------------------------------------------------------------------

namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using namespace util::crypto;

Bytes webhook_key(const std::string& secret)
{
    if (secret.compare(0, 6, "whsec_") != 0)
        throw std::invalid_argument("A webhook secret starts with whsec_");
    auto encoded = secret.substr(6);
    std::replace(encoded.begin(), encoded.end(), '+', '-');
    std::replace(encoded.begin(), encoded.end(), '/', '_');
    encoded.erase(encoded.find_last_not_of('=') + 1);
    auto key = base64url_decode(encoded);
    if (!key || base64_encode(key->data(), key->size()) != secret.substr(6))
        throw std::invalid_argument("A webhook secret is whsec_ followed by base64");
    if (key->size() < 24 || key->size() > 64)
        throw std::invalid_argument("A webhook secret encodes 24 to 64 bytes");
    return *key;
}

std::string sign_delivery(const std::string& secret, const std::string& id, long long timestamp,
                          const std::string& body)
{
    auto raw = id + "." + std::to_string(timestamp) + "." + body;
    auto signature = hmac_sha256(webhook_key(secret),
                                 reinterpret_cast<const std::uint8_t*>(raw.data()), raw.size());
    return "v1," + base64_encode(signature.data(), signature.size());
}

bool equal_bytes(const std::string& a, const std::string& b)
{
    return a.size() == b.size() &&
           constant_time_equal(reinterpret_cast<const std::uint8_t*>(a.data()),
                               reinterpret_cast<const std::uint8_t*>(b.data()), a.size());
}

std::string digest(const Json& parts)
{
    auto result = sha256(parts.dump(-1, ' ', true));
    return hex(Bytes(result.begin(), result.end()));
}
} // namespace

std::string new_webhook_secret()
{
    auto bytes = random_bytes(32);
    return "whsec_" + base64_encode(bytes.data(), bytes.size());
}

WebhookHeaders signed_headers(const std::string& secret, const std::string& message_id,
                              const std::string& subscription_id, const std::string& body)
{
    auto timestamp = static_cast<long long>(now_seconds());
    return {{"content-type", "application/json"},
            {"webhook-id", message_id},
            {"webhook-timestamp", std::to_string(timestamp)},
            {"webhook-signature", sign_delivery(secret, message_id, timestamp, body)},
            {"X-MCP-Subscription-Id", subscription_id}};
}

Json verify_webhook(const std::vector<std::string>& secrets, const WebhookHeaders& headers,
                    const std::string& body, int tolerance)
{
    WebhookHeaders lower;
    for (const auto& [name, value] : headers)
    {
        auto key = name;
        for (auto& c : key)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        lower[key] = value;
    }
    const auto& id = lower["webhook-id"];
    const auto& timestamp = lower["webhook-timestamp"];
    const auto& signatures = lower["webhook-signature"];
    if (id.empty() || timestamp.empty() || signatures.empty())
        throw WebhookVerificationError("Missing Standard Webhooks headers");
    long long sent;
    auto parsed = std::from_chars(timestamp.data(), timestamp.data() + timestamp.size(), sent);
    if (parsed.ec != std::errc{} || parsed.ptr != timestamp.data() + timestamp.size())
        throw WebhookVerificationError("Invalid webhook-timestamp");
    auto now = static_cast<long long>(now_seconds());
    if (sent < now - tolerance || sent > now + tolerance)
        throw WebhookVerificationError("Delivery timestamp is outside the tolerance");
    for (auto& secret : secrets)
    {
        auto expected = sign_delivery(secret, id, sent, body);
        std::istringstream values(signatures);
        for (std::string offered; values >> offered;)
            if (equal_bytes(expected, offered))
                return Json::parse(body);
    }
    throw WebhookVerificationError("No signature matches");
}

Json verify_webhook(const std::string& secret, const WebhookHeaders& headers,
                    const std::string& body, int tolerance)
{
    return verify_webhook(std::vector<std::string>{secret}, headers, body, tolerance);
}

std::optional<std::string> InMemoryEventLog::source_position(const std::string& name)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = positions_.find(name); it != positions_.end())
        return it->second;
    return std::nullopt;
}

void InMemoryEventLog::save_source_position(const std::string& name, const std::string& position)
{
    std::lock_guard<std::mutex> lock(mutex_);
    positions_[name] = position;
}

bool InMemoryEventLog::hold_source(const std::string& name, const std::string& holder,
                                   std::chrono::milliseconds lease)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto& current = leases_[name];
    auto now = Clock::now();
    if (current.first != holder && current.second > now)
        return false;
    current = {holder, now + lease};
    return true;
}

void EventFeed::save_position(const std::string& value)
{
    if (!log_ || stop_requested())
        throw std::logic_error("Source stopped");
    log_->save_source_position(name, value);
    position = value;
}

struct EventsExtension::Workers
{
    std::mutex mutex;
    std::condition_variable changed;
    bool stopping = false;
    bool running = false;
    bool pending = false;
    std::map<std::string, EventSource> sources;
    std::vector<std::thread> threads;
    struct Subscription
    {
        std::string id, principal, name, url, secret, last_error, failing;
        std::shared_ptr<const AccessToken> identity;
        EventPoll poll;
        double expires = 0, last_sent = 0, failed_since = 0, retry = 0;
        unsigned attempts = 0;
        bool truncated = false;
    };
    std::mutex subscriptions_mutex, delivery_mutex;
    std::map<std::string, Subscription> subscriptions;
    std::map<std::string, double> verified;
    std::map<std::string, std::deque<double>> checks;
};

void EventsExtension::add_source(std::string name, EventSource source)
{
    if (name.empty() || !source)
        throw std::invalid_argument("A source needs a name and a callable");
    auto& w = *workers_;
    std::lock_guard<std::mutex> lock(w.mutex);
    if (w.running)
        throw std::logic_error("Register sources before starting workers");
    if (!w.sources.emplace(std::move(name), std::move(source)).second)
        throw std::invalid_argument("An event source with this name is already registered");
}

void EventsExtension::start_workers()
{
    launch(false);
}
void EventsExtension::run_sources()
{
    launch(true);
}

void EventsExtension::launch(bool standalone)
{
    auto& w = *workers_;
    std::unique_lock<std::mutex> lock(w.mutex);
    if (w.running)
        return;
    auto* log = dynamic_cast<SourceLog*>(options_.log.get());
    bool sources = (standalone || options_.sources) && !w.sources.empty();
    if (sources && !log)
        throw std::invalid_argument("An event source requires a log with positions and leases");
    w.stopping = false;
    w.running = true;
    try
    {
        if (sources)
            for (const auto& entry : w.sources)
                w.threads.emplace_back(
                    [&w, log, name = entry.first, source = entry.second]
                    {
                        auto holder = uuid4_hex();
                        auto delay = 1s;
                        auto wait = [&w](std::chrono::milliseconds duration)
                        {
                            std::unique_lock<std::mutex> lock(w.mutex);
                            return w.changed.wait_for(lock, duration, [&] { return w.stopping; });
                        };
                        while (!wait(0ms))
                        {
                            auto started = Clock::now();
                            try
                            {
                                if (!log->hold_source(name, holder, 30s))
                                {
                                    if (wait(10s))
                                        break;
                                    continue;
                                }
                                EventFeed feed;
                                feed.log_ = log;
                                feed.name = name;
                                feed.position = log->source_position(name);
                                bool done = false, lost = false;
                                feed.stop_requested = [&]
                                {
                                    std::lock_guard<std::mutex> lock(w.mutex);
                                    return lost || w.stopping;
                                };
                                feed.wait = [&](std::chrono::milliseconds duration)
                                {
                                    std::unique_lock<std::mutex> lock(w.mutex);
                                    return w.changed.wait_for(lock, duration,
                                                              [&] { return lost || w.stopping; });
                                };
                                std::thread renew(
                                    [&]
                                    {
                                        std::unique_lock<std::mutex> lock(w.mutex);
                                        while (!w.changed.wait_for(lock, 10s, [&]
                                                                   { return done || w.stopping; }))
                                        {
                                            lock.unlock();
                                            bool held = false;
                                            try
                                            {
                                                held = log->hold_source(name, holder, 30s);
                                            }
                                            catch (...)
                                            {
                                            }
                                            lock.lock();
                                            if (!held)
                                            {
                                                lost = true;
                                                w.changed.notify_all();
                                                return;
                                            }
                                        }
                                    });
                                try
                                {
                                    source(feed);
                                }
                                catch (...)
                                {
                                }
                                {
                                    std::lock_guard<std::mutex> lock(w.mutex);
                                    done = true;
                                    w.changed.notify_all();
                                }
                                renew.join();
                            }
                            catch (...)
                            {
                            }
                            if (Clock::now() - started >= 60s)
                                delay = 1s;
                            if (wait(delay))
                                break;
                            delay = std::min(60s, delay * 2);
                        }
                        try
                        {
                            log->hold_source(name, holder, 0ms);
                        }
                        catch (...)
                        {
                        }
                    });
        if (!standalone && options_.webhooks && options_.webhooks->sender)
            w.threads.emplace_back(
                [this, &w]
                {
                    std::unique_lock<std::mutex> lock(w.mutex);
                    while (!w.stopping)
                    {
                        w.pending = false;
                        lock.unlock();
                        try
                        {
                            deliver_webhooks();
                        }
                        catch (...)
                        {
                        }
                        lock.lock();
                        w.changed.wait_for(lock, options_.webhooks->interval,
                                           [&] { return w.pending || w.stopping; });
                    }
                });
    }
    catch (...)
    {
        lock.unlock();
        stop_workers();
        throw;
    }
}

void EventsExtension::stop_workers()
{
    auto& w = *workers_;
    std::unique_lock<std::mutex> lock(w.mutex);
    if (!w.running || w.stopping)
        return;
    w.stopping = true;
    w.changed.notify_all();
    lock.unlock();
    for (auto& thread : w.threads)
        thread.join();
    lock.lock();
    w.threads.clear();
    w.running = false;
}

namespace
{
std::string webhook_time(double epoch)
{
    auto timestamp = isoformat_utc(epoch);
    timestamp.resize(timestamp.size() - 6);
    return timestamp + "Z";
}

struct PostFailure
{
    std::string category;
    bool retry = true;
};

std::string post_delivery(const WebhookDelivery& delivery, const std::string& url,
                          const std::string& secret, const std::string& message_id,
                          const std::string& subscription_id, const Json& payload)
{
    auto body = payload.dump(-1, ' ', true);
    auto headers = signed_headers(secret, message_id, subscription_id, body);
    std::pair<int, std::string> result;
    try
    {
        if (delivery.post)
            result = delivery.post(url, headers, body);
        else
        {
#ifdef FASTMCPP_HAS_SERVER_AUTH
            auth::ssrf::FetchOptions options;
            options.timeout = options.overall_timeout = delivery.timeout;
            options.max_size = 65536;
            options.request_headers = std::move(headers);
            for (int status = 200; status < 600; ++status)
                options.allowed_status_codes.insert(status);
            auto response =
                auth::ssrf::detail::checked_request(url, std::move(options), std::move(body));
            result = {response.status_code, std::move(response.content)};
#else
            throw PostFailure{"transport_unavailable", false};
#endif
        }
    }
#ifdef FASTMCPP_HAS_SERVER_AUTH
    catch (const auth::ssrf::SSRFError&)
    {
        throw PostFailure{"connection_refused"};
    }
#endif
    catch (const std::exception&)
    {
        throw PostFailure{"connection_refused"};
    }
    auto status = result.first;
    if (status < 200 || status >= 300)
        throw PostFailure{status >= 400 && status < 500 ? "http_4xx" : "http_5xx",
                          status != 410 && status != 413};
    return result.second.size() > 65536 ? std::string{} : result.second;
}
} // namespace

Json EventsExtension::handle_webhook(const ExtensionRequest& request, bool remove)
{
    auto params = subscribe_params(request.params, false);
    auto reg = subscription(request, params.name, params.arguments);
    auto& delivery = *options_.webhooks;
    const auto principal = current_principal();
    if (!principal || !current_access_token())
        throw McpError(kEventsForbidden, "Webhook delivery requires an authenticated client");
    if (!request.params.contains("delivery") || !request.params["delivery"].is_object())
        throw invalid_params();
    const auto& target = request.params["delivery"];
    if (!target.contains("url") || !target["url"].is_string())
        throw invalid_params();
    auto url = target["url"].get<std::string>();
    auto id = "sub_" +
              digest(Json::array({*principal, url, params.name, params.arguments})).substr(0, 24);
    auto& w = *workers_;
    std::unique_lock<std::mutex> lock(w.subscriptions_mutex);
    auto now = now_seconds();
    for (auto it = w.subscriptions.begin(); it != w.subscriptions.end();)
        if (it->second.expires <= now)
            it = w.subscriptions.erase(it);
        else
            ++it;
    auto existing = w.subscriptions.find(id);
    if (remove)
    {
        if (existing == w.subscriptions.end())
            throw McpError(kEventsNotFound, "No such subscription", Json{{"kind", "subscription"}});
        w.subscriptions.erase(existing);
        return Json{{"resultType", "complete"}};
    }
    if ((target.contains("mode") && target["mode"] != "webhook") || !target.contains("secret") ||
        !target["secret"].is_string())
        throw invalid_params();
    auto secret = target["secret"].get<std::string>();
    std::string host;
    try
    {
        auto parsed = internal::pyurl::urlsplit(url);
        host = internal::pyurl::hostname(parsed).value_or("");
        if (parsed.scheme != "https" || host.empty() || internal::pyurl::port(parsed) == 0 ||
            parsed.netloc.find_first_of("@\\") != std::string::npos ||
            url.find_first_of("\r\n") != std::string::npos || url.find('\0') != std::string::npos)
            throw std::invalid_argument("url");
    }
    catch (const std::invalid_argument&)
    {
        throw McpError(mcp::kInvalidParams, "delivery.url must be an https URL");
    }
    try
    {
        webhook_key(secret);
    }
    catch (const std::invalid_argument& error)
    {
        throw McpError(mcp::kInvalidParams, std::string("delivery.secret: ") + error.what());
    }
    reg->arguments(params.arguments);
    auto ttl = int_param(request.params, "ttlMs", "ttl_ms", 0);
    auto grant =
        ttl ? std::clamp(std::chrono::milliseconds(*ttl), delivery.min_ttl, delivery.max_ttl)
            : delivery.max_ttl;
    bool refresh = existing != w.subscriptions.end();
    if (!refresh && delivery.max_subscriptions_per_client)
    {
        std::size_t count = 0;
        for (auto& [key, value] : w.subscriptions)
            if (value.principal == *principal)
                ++count;
        if (count >= *delivery.max_subscriptions_per_client)
            throw McpError(kEventsResourceExhausted, "Too many webhook subscriptions");
    }
    Workers::Subscription sub;
    if (refresh)
        sub = existing->second;
    else
    {
        sub.id = id;
        sub.principal = *principal;
        sub.name = params.name;
        sub.url = url;
        sub.poll.arguments = params.arguments;
        sub.poll.cursor = params.cursor;
        if (params.cursor)
            sub.poll.max_age_ms = params.max_age_ms;
        sub.poll.max_events = 1;
    }
    auto identity = std::make_shared<AccessToken>(*current_access_token());
    identity->token.clear();
    sub.identity = identity;
    sub.secret = secret;
    lock.unlock();
    EventBatch batch;
    try
    {
        batch = poll(sub.name, sub.poll);
    }
    catch (const McpError& error)
    {
        if (refresh && is_terminal(error.code()))
        {
            lock.lock();
            w.subscriptions.erase(id);
        }
        throw;
    }
    if (!refresh)
    {
        if (!params.cursor || (batch.truncated && batch.events.empty()))
        {
            sub.poll.cursor = batch.cursor;
            sub.poll.max_age_ms.reset();
        }
        if (!sub.poll.cursor)
            throw McpError(kEventsUnsupported, "Event has no replay cursor");
        sub.truncated = batch.truncated;
    }

    auto verification = digest(Json::array({*principal, url}));
    lock.lock();
    for (auto it = w.verified.begin(); it != w.verified.end();)
        if (it->second <= now)
            it = w.verified.erase(it);
        else
            ++it;
    if (!w.verified.count(verification))
    {
        if (delivery.max_verifications_per_host)
        {
            for (auto it = w.checks.begin(); it != w.checks.end();)
            {
                auto& history = it->second;
                while (!history.empty() && history.front() <= now - 60)
                    history.pop_front();
                if (history.empty())
                    it = w.checks.erase(it);
                else
                    ++it;
            }
            auto& history = w.checks[host];
            if (history.size() >= *delivery.max_verifications_per_host)
                throw McpError(kEventsResourceExhausted, "Too many webhook verification requests");
            history.push_back(now);
        }
        lock.unlock();
        auto challenge = base64url_encode(random_bytes(24));
        try
        {
            auto response =
                post_delivery(delivery, url, secret, "msg_verification_" + hex(random_bytes(12)),
                              id, Json{{"type", "verification"}, {"challenge", challenge}});
            auto answer = Json::parse(response, nullptr, false);
            if (!answer.contains("challenge") || !answer["challenge"].is_string() ||
                !equal_bytes(answer["challenge"].get<std::string>(), challenge))
                throw McpError(kCallbackEndpointError,
                               "The callback endpoint did not echo the challenge",
                               Json{{"reason", "challenge_failed"}});
        }
        catch (const PostFailure& failure)
        {
            throw McpError(kCallbackEndpointError, "The callback endpoint could not be verified",
                           Json{{"reason", failure.category}});
        }
        lock.lock();
    }
    now = now_seconds();
    w.verified[verification] = now + delivery.max_ttl.count() / 1000.0;
    if (auto current = w.subscriptions.find(id); current != w.subscriptions.end())
    {
        auto latest = current->second;
        latest.identity = sub.identity;
        latest.secret = sub.secret;
        sub = std::move(latest);
        refresh = true;
    }
    else if (delivery.max_subscriptions_per_client)
    {
        std::size_t count = 0;
        for (const auto& item : w.subscriptions)
            if (item.second.principal == *principal)
                ++count;
        if (count >= *delivery.max_subscriptions_per_client)
            throw McpError(kEventsResourceExhausted, "Too many webhook subscriptions");
    }
    sub.expires = now + grant.count() / 1000.0;
    Json out = {{"id", id},
                {"refreshBefore", webhook_time(sub.expires)},
                {"truncated", sub.truncated},
                {"resultType", "complete"}};
    if (sub.poll.cursor)
        out["cursor"] = *sub.poll.cursor;
    if (refresh)
    {
        Json status = {{"active", true}};
        if (sub.last_sent)
            status["lastDeliveryAt"] = webhook_time(sub.last_sent);
        if (sub.failed_since)
            status["failedSince"] = webhook_time(sub.failed_since);
        if (!sub.last_error.empty())
            status["lastError"] = sub.last_error;
        out["deliveryStatus"] = status;
    }
    sub.truncated = false;
    w.subscriptions[id] = std::move(sub);
    return out;
}

void EventsExtension::deliver_webhooks()
{
    if (!options_.webhooks)
        throw std::logic_error("Webhook delivery is not configured");
    auto& delivery = *options_.webhooks;
    auto& w = *workers_;
    std::unique_lock<std::mutex> sending(w.delivery_mutex, std::try_to_lock);
    if (!sending)
        return;
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(w.subscriptions_mutex);
        for (auto& [id, sub] : w.subscriptions)
            if (sub.retry <= now_seconds())
                ids.push_back(id);
    }
    for (auto& id : ids)
    {
        for (int pass = 0; pass < 100; ++pass)
        {
            std::unique_lock<std::mutex> lock(w.subscriptions_mutex);
            auto it = w.subscriptions.find(id);
            if (it == w.subscriptions.end())
                break;
            if (it->second.expires <= now_seconds())
            {
                w.subscriptions.erase(it);
                break;
            }
            auto sub = it->second;
            lock.unlock();
            EventBatch batch;
            try
            {
                AccessTokenScope token(sub.identity);
                RequestScopeGuard scope(nullptr);
                batch = poll(sub.name, sub.poll);
            }
            catch (const McpError& error)
            {
                if (is_terminal(error.code()))
                {
                    lock.lock();
                    if (w.subscriptions.erase(id))
                    {
                        lock.unlock();
                        try
                        {
                            post_delivery(
                                delivery, sub.url, sub.secret,
                                "msg_terminated_" + digest(Json::array({id, ""})).substr(0, 24), id,
                                Json{{"type", "terminated"}, {"error", error_payload(error)}});
                        }
                        catch (const PostFailure&)
                        {
                        }
                    }
                }
                break;
            }
            auto start = sub.poll.cursor.value_or("");
            auto send = [&](const std::string& message_id, const Json& data)
            {
                lock.lock();
                auto current = w.subscriptions.find(id);
                if (current == w.subscriptions.end() || current->second.expires <= now_seconds())
                {
                    lock.unlock();
                    return false;
                }
                sub.secret = current->second.secret;
                lock.unlock();
                try
                {
                    post_delivery(delivery, sub.url, sub.secret, message_id, id, data);
                    if (sub.failing.empty() || sub.failing == message_id)
                    {
                        sub.failing.clear();
                        sub.last_error.clear();
                        sub.failed_since = 0;
                        sub.retry = 0;
                        sub.attempts = 0;
                    }
                    if (!data.contains("type"))
                        sub.last_sent = now_seconds();
                    return true;
                }
                catch (const PostFailure& error)
                {
                    auto now = now_seconds();
                    sub.last_error = error.category;
                    if (sub.failing != message_id)
                    {
                        sub.failing = message_id;
                        sub.failed_since = now;
                        sub.attempts = 0;
                    }
                    if (error.retry &&
                        (now - sub.failed_since) * 1000.0 <= delivery.retry_window.count())
                    {
                        sub.retry = now + std::min(120.0, delivery.interval.count() / 1000.0 *
                                                              std::pow(2.0, sub.attempts++));
                        return false;
                    }
                    sub.failed_since = 0;
                    sub.retry = 0;
                    sub.failing.clear();
                    return true;
                }
            };
            bool advance = true;
            if (batch.truncated)
            {
                sub.truncated = true;
                advance = send(
                    "msg_gap_" + digest(Json::array({id, start})).substr(0, 24),
                    Json{{"type", "gap"},
                         {"cursor", batch.events.empty() ? batch.cursor.value_or("") : start}});
            }
            auto previous = start;
            for (size_t i = 0; advance && i < batch.events.size(); ++i)
            {
                auto event = batch.events[i];
                if (!event.event_id || event.event_id->empty())
                    event.event_id = digest(Json::array(
                        {previous,
                         event.timestamp ? Json(webhook_time(*event.timestamp)) : Json(nullptr),
                         event.data}));
                previous = *event.event_id;
                auto payload = occurrence(sub.name, event);
                payload["timestamp"] = webhook_time(event.timestamp.value_or(now_seconds()));
                payload["cursor"] =
                    i + 1 == batch.events.size() ? batch.cursor.value_or("") : start;
                advance = send("msg_" + digest(Json::array({id, previous})).substr(0, 32), payload);
            }
            if (advance)
            {
                sub.poll.cursor = batch.cursor;
                if (!batch.has_more)
                    sub.poll.max_age_ms.reset();
            }
            lock.lock();
            auto current = w.subscriptions.find(id);
            if (current == w.subscriptions.end())
                break;
            sub.secret = current->second.secret;
            sub.expires = current->second.expires;
            sub.identity = current->second.identity;
            current->second = std::move(sub);
            if (!advance || (!batch.has_more && batch.events.empty()) || !batch.cursor ||
                *batch.cursor == start)
                break;
        }
    }
}
EventsExtension::EventsExtension() : EventsExtension(Options{}) {}

EventsExtension::EventsExtension(Options options)
    : workers_(std::make_unique<Workers>()), options_(std::move(options))
{
    if (options_.poll_interval_ms < 0)
        throw std::invalid_argument("poll_interval_ms must not be negative");
    if (options_.webhooks)
    {
        const auto& delivery = *options_.webhooks;
        if (delivery.min_ttl > delivery.max_ttl || delivery.min_ttl < 0ms ||
            delivery.interval <= 0ms || !std::isfinite(delivery.timeout) || delivery.timeout <= 0)
            throw std::invalid_argument("Invalid webhook delivery timing");
    }
    if (!options_.log)
        options_.log = std::make_shared<InMemoryEventLog>(options_.emit_buffer);
}

EventsExtension::~EventsExtension()
{
    stop_workers();
}

void EventsExtension::add_event(EventType type)
{
    if (type.name.empty())
        throw std::invalid_argument("An event type needs a name.");
    if (!type.input_schema)
        type.input_schema = OrderedJson{{"additionalProperties", false},
                                        {"properties", OrderedJson::object()},
                                        {"type", "object"}};
    if (type.input_schema)
    {
        if (auto reason = mcp::find_invalid_x_mcp_header(plain(*type.input_schema)))
            throw std::invalid_argument("Event " + internal::pyurl::py_repr(type.name) +
                                        " has an invalid x-mcp-header: " + *reason);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (registrations_.count(type.name))
        throw std::invalid_argument("An event named " + internal::pyurl::py_repr(type.name) +
                                    " is already registered.");
    auto registration = std::make_shared<Registration>();
    registration->log = options_.log;
    const std::string name = type.name;
    registration->type = std::move(type);
    registrations_.emplace(name, std::move(registration));
}

std::shared_ptr<EventsExtension::Registration> EventsExtension::find(const std::string& name) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = registrations_.find(name);
    return it == registrations_.end() ? nullptr : it->second;
}

void EventsExtension::set_reader(const std::string& name, EventReader reader)
{
    auto registration = find(name);
    if (!registration)
        throw std::invalid_argument("No event named " + internal::pyurl::py_repr(name) +
                                    " is registered.");
    if (!reader)
        throw std::invalid_argument("A reader must be callable.");
    std::lock_guard<std::mutex> lock(registration->mutex);
    if (registration->reader)
        throw std::invalid_argument("The event " + internal::pyurl::py_repr(name) +
                                    " already has a reader.");
    registration->reader = std::make_shared<const EventReader>(std::move(reader));
}

void EventsExtension::emit(const std::string& name, const Json& data,
                           std::optional<std::string> event_id, std::optional<double> timestamp,
                           std::optional<Json> meta)
{
    auto registration = find(name);
    if (!registration)
        throw std::invalid_argument("No event named " + internal::pyurl::py_repr(name) +
                                    " is registered.");
    if (registration->current_reader())
        throw std::invalid_argument("The event " + internal::pyurl::py_repr(name) +
                                    " is read from an upstream; emit() is for event types "
                                    "without a reader.");
    std::vector<pyjson::LineError> errors;
    auto payload = registration->as_payload(data, &errors);
    if (!payload)
        throw std::invalid_argument(pyjson::validation_error_str(name, errors));
    Event event;
    event.data = std::move(*payload);
    // Generated once here, so every poll and stream sees the same id.
    event.event_id = event_id && !event_id->empty() ? std::move(event_id) : uuid4_hex();
    event.timestamp = timestamp ? *timestamp : now_seconds();
    if (meta && !meta->is_null())
        event.meta = std::move(meta);
    options_.log->append(name, event);
    if (options_.webhooks)
    {
        std::lock_guard<std::mutex> lock(workers_->mutex);
        workers_->pending = true;
        workers_->changed.notify_all();
    }
}

Json EventsExtension::descriptors() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    Json out = Json::array();
    for (const auto& [name, registration] : registrations_)
    {
        auto descriptor = registration->descriptor(options_.push);
        if (options_.webhooks)
            descriptor["delivery"].push_back("webhook");
        out.push_back(std::move(descriptor));
    }
    return out;
}

EventBatch EventsExtension::poll(const std::string& name, const EventPoll& poll)
{
    auto registration = find(name);
    if (!registration)
        throw McpError(kEventsNotFound, "Unknown event: " + name, Json{{"kind", "event"}});
    try
    {
        return registration->poll(poll);
    }
    catch (const McpError&)
    {
        throw;
    }
    catch (const PayloadInvalid&)
    {
        throw invalid_params();
    }
    catch (const std::exception&)
    {
        throw internal_server_error();
    }
}

std::vector<MethodBinding> EventsExtension::methods()
{
    std::set<std::string> versions;
    for (const auto& v : protocol::kModernVersions)
        versions.insert(std::string(v));
    std::vector<MethodBinding> bindings = {
        MethodBinding(
            "events/list", [this](const ExtensionRequest& r) { return handle_list(r); }, versions),
        MethodBinding(
            "events/poll", [this](const ExtensionRequest& r) { return handle_poll(r); }, versions),
        MethodBinding(
            "events/stream", [this](const ExtensionRequest& r) { return handle_stream(r); },
            versions),
    };
    if (options_.webhooks)
    {
        bindings.emplace_back(
            "events/subscribe",
            [this](const ExtensionRequest& r) { return handle_webhook(r, false); }, versions);
        bindings.emplace_back(
            "events/unsubscribe",
            [this](const ExtensionRequest& r) { return handle_webhook(r, true); }, versions);
    }
    return bindings;
}

Json EventsExtension::handle_list(const ExtensionRequest& request)
{
    const Json& params = request.params;
    std::optional<std::string> cursor;
    if (params.is_object())
        cursor = string_param(params, "cursor");
    const Json all = descriptors();
    const int page_size = server().list_page_size();
    Json result = Json::object();
    if (page_size <= 0)
    {
        result["events"] = all;
        result["resultType"] = "complete";
        return result;
    }
    std::size_t offset = 0;
    if (cursor && !cursor->empty())
    {
        auto decoded = decode_list_cursor(*cursor);
        if (!decoded)
            throw McpError(mcp::kInvalidParams, "Invalid cursor: " + *cursor);
        offset = *decoded;
    }
    const std::size_t size = static_cast<std::size_t>(page_size);
    Json page = Json::array();
    for (std::size_t i = offset; i < all.size() && i - offset < size; ++i)
        page.push_back(all[i]);
    result["events"] = std::move(page);
    if (offset < all.size() && all.size() - offset > size)
        result["nextCursor"] = encode_list_cursor(offset + size);
    result["resultType"] = "complete";
    return result;
}

std::shared_ptr<EventsExtension::Registration>
EventsExtension::subscription(const ExtensionRequest& request, const std::string& name,
                              const Json& arguments)
{
    // On HTTP the request names its event in Mcp-Name, which must agree.
    if (request.headers && (!request.mcp_name_header || *request.mcp_name_header != name))
        throw McpError(mcp::kHeaderMismatch,
                       std::string(mcp::kNameHeader) + " header does not match the event name");
    auto registration = find(name);
    if (!registration)
        throw McpError(kEventsNotFound, "Unknown event: " + name, Json{{"kind", "event"}});
    if (request.headers && registration->type.input_schema)
    {
        if (auto rejection = mcp::validate_mcp_param_headers(
                plain(*registration->type.input_schema), arguments, *request.headers))
            throw McpError(mcp::kHeaderMismatch, *rejection);
    }
    return registration;
}

Json EventsExtension::handle_poll(const ExtensionRequest& request)
{
    const SubscribeParams params = subscribe_params(request.params, false);
    auto registration = subscription(request, params.name, params.arguments);
    EventPoll poll;
    poll.arguments = params.arguments;
    poll.cursor = params.cursor;
    poll.max_age_ms = params.max_age_ms;
    poll.max_events = params.max_events;
    EventBatch batch = this->poll(params.name, poll);

    Json events = Json::array();
    for (const auto& event : batch.events)
        events.push_back(occurrence(params.name, event));
    Json result = {{"events", std::move(events)}};
    if (batch.cursor)
        result["cursor"] = *batch.cursor;
    result["truncated"] = batch.truncated;
    result["hasMore"] = batch.has_more;
    result["nextPollMs"] = batch.next_poll_ms.value_or(options_.poll_interval_ms);
    result["resultType"] = "complete";
    return result;
}

Json EventsExtension::handle_stream(const ExtensionRequest& request)
{
    const SubscribeParams params = subscribe_params(request.params, true);
    if (!options_.push)
        throw McpError(kEventsUnsupported, "Push delivery is not offered by this server",
                       Json{{"feature", "deliveryMode"}, {"value", "push"}});
    if (!listen_streams_available())
        throw McpError(kEventsUnsupported, "This server's HTTP responses cannot carry a stream",
                       Json{{"feature", "deliveryMode"}, {"value", "push"}});
    auto registration = subscription(request, params.name, params.arguments);
    if (request.id.is_null())
        throw McpError(mcp::kInvalidRequest, "events/stream requires a request id");
    const long long requested = params.heartbeat_ms.value_or(kDefaultHeartbeatMs);
    const int heartbeat_ms = static_cast<int>(
        std::min<long long>(std::max<long long>(requested, kMinHeartbeatMs), kMaxHeartbeatMs));

    EventPoll poll;
    poll.arguments = params.arguments;
    poll.cursor = params.cursor;
    poll.max_age_ms = params.max_age_ms;
    EventBatch batch = this->poll(params.name, poll);
    // A backlog's cursor is the position after all of it, so a client that
    // stops partway must still hold the position it asked from.
    const bool resumable = !batch.events.empty() && params.cursor.has_value();
    std::optional<std::string> cursor = resumable ? params.cursor : batch.cursor;

    auto stream = std::make_shared<Stream>(request.id, registration, params.arguments,
                                           std::move(batch), std::move(cursor), heartbeat_ms,
                                           options_.poll_interval_ms, server_info_of(server()));
    return park_server_stream(std::move(stream));
}

} // namespace fastmcpp::server
