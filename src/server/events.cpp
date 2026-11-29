#include "fastmcpp/server/events.hpp"

#include "../internal/pyjson.hpp"
#include "../internal/pylax.hpp"
#include "../internal/pyurl.hpp"
#include "fastmcpp/app.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/mcp/envelope.hpp"
#include "fastmcpp/mcp/subscriptions.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/server/subscriptions.hpp"
#include "fastmcpp/util/crypto.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <limits>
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

// datetime.isoformat() of a UTC time: microseconds only when non-zero.
std::string isoformat_utc(double epoch)
{
    auto secs = static_cast<std::int64_t>(std::floor(epoch));
    auto micros =
        static_cast<std::int64_t>(std::llround((epoch - static_cast<double>(secs)) * 1e6));
    if (micros >= 1000000)
    {
        secs += 1;
        micros -= 1000000;
    }
    const std::time_t t = static_cast<std::time_t>(secs);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    std::string out = buf;
    if (micros)
    {
        std::snprintf(buf, sizeof buf, ".%06lld", static_cast<long long>(micros));
        out += buf;
    }
    return out + "+00:00";
}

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
        if (!type.input_schema)
            return given;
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

EventsExtension::EventsExtension() : EventsExtension(Options{}) {}

EventsExtension::EventsExtension(Options options) : options_(std::move(options))
{
    if (options_.poll_interval_ms < 0)
        throw std::invalid_argument("poll_interval_ms must not be negative");
    if (!options_.log)
        options_.log = std::make_shared<InMemoryEventLog>(options_.emit_buffer);
}

EventsExtension::~EventsExtension() = default;

void EventsExtension::add_event(EventType type)
{
    if (type.name.empty())
        throw std::invalid_argument("An event type needs a name.");
    if (type.for_subscription && !type.input_schema)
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
}

Json EventsExtension::descriptors() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    Json out = Json::array();
    for (const auto& [name, registration] : registrations_)
        out.push_back(registration->descriptor(options_.push));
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
    return {
        MethodBinding(
            "events/list", [this](const ExtensionRequest& r) { return handle_list(r); }, versions),
        MethodBinding(
            "events/poll", [this](const ExtensionRequest& r) { return handle_poll(r); }, versions),
        MethodBinding(
            "events/stream", [this](const ExtensionRequest& r) { return handle_stream(r); },
            versions),
    };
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
