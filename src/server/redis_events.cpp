#include "fastmcpp/server/redis_events.hpp"

#include "event_time.hpp"
#include "redis_connection.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <stdexcept>

namespace fastmcpp::server
{
namespace
{
using namespace std::chrono_literals;
constexpr const char* start_id = "0-0";
using StreamID = std::pair<std::uint64_t, std::uint64_t>;

std::optional<StreamID> stream_id(const std::string& text)
{
    StreamID id{};
    auto begin = text.data(), end = begin + text.size();
    auto time = std::from_chars(begin, end, id.first);
    if (time.ec != std::errc() || time.ptr == end || *time.ptr != '-')
        return std::nullopt;
    auto sequence = std::from_chars(time.ptr + 1, end, id.second);
    if (sequence.ec != std::errc() || sequence.ptr != end)
        return std::nullopt;
    return id;
}

StreamID order(const std::string& id)
{
    auto value = stream_id(id);
    if (!value)
        throw std::runtime_error("Invalid stream ID in Redis reply");
    return *value;
}

// RESP2 sends alternating keys and values. RESP3 can use a map instead.
Json fields(const Json& reply)
{
    if (reply.is_object())
        return reply;
    if (!reply.is_array() || reply.size() % 2 != 0)
        throw std::runtime_error("Malformed Redis field list");
    auto result = Json::object();
    for (std::size_t i = 0; i < reply.size(); i += 2)
        result[reply.at(i).get<std::string>()] = reply.at(i + 1);
    return result;
}

const Json& rows(const Json& reply)
{
    static const Json empty = Json::array();
    if (reply.is_null() || reply.empty())
        return empty;
    if (reply.is_object())
    {
        const auto& entries = reply.begin().value();
        // Some clients wrap the entire list of RESP3 entries in a second array.
        if (entries.size() == 1 && entries.at(0).is_array() &&
            (entries.at(0).empty() || entries.at(0).at(0).is_array()))
            return entries.at(0);
        return entries;
    }
    return reply.at(0).at(1);
}

std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

/// Parse ISO 8601 timestamps with fractional seconds and optional UTC offsets.
/// YYYY-MM-DD[T ]HH:MM:SS[.ffffff][+HH:MM|Z]. nullopt otherwise.
std::optional<double> parse_isoformat(const std::string& s)
{
    // The fixed-width decimal field at s[pos, pos + n), or -1.
    const auto field = [&s](std::size_t pos, std::size_t n)
    {
        if (pos + n > s.size())
            return -1;
        int v = 0;
        for (std::size_t k = pos; k < pos + n; ++k)
        {
            if (!std::isdigit(static_cast<unsigned char>(s[k])))
                return -1;
            v = v * 10 + (s[k] - '0');
        }
        return v;
    };
    if (s.size() < 19 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != ' ') ||
        s[13] != ':' || s[16] != ':')
        return std::nullopt;
    const int y = field(0, 4), mo = field(5, 2), d = field(8, 2);
    const int h = field(11, 2), mi = field(14, 2), se = field(17, 2);
    if (y < 1 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 ||
        se < 0 || se > 59)
        return std::nullopt;
    std::size_t i = 19;
    double frac = 0;
    if (i < s.size() && s[i] == '.')
    {
        std::size_t j = i + 1;
        std::string digits;
        while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j])))
            digits.push_back(s[j++]);
        if (digits.empty())
            return std::nullopt;
        frac = std::stod("0." + digits);
        i = j;
    }
    int offset = 0;
    if (i < s.size())
    {
        if (s[i] == 'Z')
            ++i;
        else if (s[i] == '+' || s[i] == '-')
        {
            const int oh = field(i + 1, 2), om = field(i + 4, 2);
            if (oh < 0 || oh > 23 || om < 0 || om > 59 || s[i + 3] != ':')
                return std::nullopt;
            offset = (oh * 3600 + om * 60) * (s[i] == '-' ? -1 : 1);
            i += 6;
        }
    }
    if (i != s.size())
        return std::nullopt;
    const std::int64_t days =
        days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d));
    return static_cast<double>(days * 86400 + h * 3600 + mi * 60 + se - offset) + frac;
}

Event decode(const Json& row)
{
    auto record = Json::parse(fields(row.at(1)).at("event").get<std::string>());
    Event event;
    event.data = record.at("data");
    if (record.contains("event_id") && !record["event_id"].is_null())
        event.event_id = record["event_id"].get<std::string>();
    if (record.contains("timestamp") && !record["timestamp"].is_null())
    {
        event.timestamp = parse_isoformat(record["timestamp"].get<std::string>());
        if (!event.timestamp)
            throw std::runtime_error("Invalid event timestamp in Redis");
    }
    if (record.contains("meta") && !record["meta"].is_null())
        event.meta = record["meta"];
    return event;
}

} // namespace

RedisEventLog::RedisEventLog(const std::string& url, std::string name, std::size_t max_events)
    : RedisEventLog(event_detail::redis_command(url), std::move(name), max_events)
{
}

RedisEventLog::RedisEventLog(Command execute, std::string name, std::size_t max_events)
    : execute_(std::move(execute)), prefix_(std::move(name) + ":"), max_events_(max_events)
{
    if (!execute_)
        throw std::invalid_argument("RedisEventLog requires a command executor");
    if (!max_events_)
        throw std::invalid_argument("max_events must be at least 1");
}

Json RedisEventLog::stream_info(const std::string& key) const
{
    if (execute_({"EXISTS", key}, 0ms) == 0)
        return nullptr;
    return fields(execute_({"XINFO", "STREAM", key}, 0ms));
}

std::string RedisEventLog::head(const std::string& name)
{
    const auto info = stream_info(prefix_ + "events:" + name);
    return info.is_null() ? start_id : info.at("last-generated-id").get<std::string>();
}

void RedisEventLog::append(const std::string& name, const Event& event)
{
    Json record = {{"data", event.data},
                   {"event_id", event.event_id ? Json(*event.event_id) : Json(nullptr)},
                   {"timestamp", event.timestamp
                                     ? Json(event_detail::isoformat_utc(*event.timestamp))
                                     : Json(nullptr)},
                   {"meta", event.meta.value_or(nullptr)}};
    execute_({"XADD", prefix_ + "events:" + name, "MAXLEN", "~", std::to_string(max_events_), "*",
              "event", record.dump()},
             0ms);
}

LogRead RedisEventLog::read(const std::string& name, const std::string& cursor, std::size_t count)
{
    if (count >= static_cast<std::size_t>((std::numeric_limits<long long>::max)()))
        throw std::invalid_argument("Redis read count is too large");
    const std::string key = prefix_ + "events:" + name;
    LogRead result;
    const auto position = stream_id(cursor);
    result.start = position ? cursor : start_id;
    const auto reply =
        execute_({"XREAD", "COUNT", std::to_string(count + 1), "STREAMS", key, result.start}, 0ms);
    // Inspect trim metadata after reading so a concurrent trim cannot hide a gap.
    const auto info = stream_info(key);
    const auto& entries = rows(reply);
    result.more = entries.size() > count;
    for (std::size_t i = 0; i < std::min(count, entries.size()); ++i)
    {
        const auto& row = entries.at(i);
        result.entries.emplace_back(row.at(0).get<std::string>(), decode(row));
    }
    if (!position || info.is_null())
        result.truncated = !position || cursor != start_id;
    else
    {
        auto last = info.at("last-generated-id").get<std::string>();
        if (*position > order(last))
        {
            result.start = std::move(last);
            result.truncated = true;
        }
        else
        {
            auto length = info.value("length", std::uint64_t(0));
            const bool trimmed = info.contains("entries-added")
                                     ? info.at("entries-added").get<std::uint64_t>() > length
                                     : length >= max_events_;
            if (trimmed && info.contains("first-entry") && !info["first-entry"].empty())
                result.truncated = *position < order(info["first-entry"].at(0).get<std::string>());
        }
    }
    result.cursor = result.entries.empty() ? result.start : result.entries.back().first;
    return result;
}

bool RedisEventLog::wait(const std::string& name, const std::optional<std::string>& cursor,
                         std::chrono::milliseconds timeout)
{
    auto block = std::max(1ms, timeout);
    const auto reply =
        execute_({"XREAD", "COUNT", "1", "BLOCK", std::to_string(block.count()), "STREAMS",
                  prefix_ + "events:" + name, cursor && !cursor->empty() ? *cursor : "$"},
                 block);
    return !rows(reply).empty();
}

std::optional<std::string> RedisEventLog::source_position(const std::string& name)
{
    const auto reply = execute_({"GET", prefix_ + "events-source:" + name}, 0ms);
    if (reply.is_null())
        return std::nullopt;
    return reply.get<std::string>();
}

void RedisEventLog::save_source_position(const std::string& name, const std::string& position)
{
    execute_({"SET", prefix_ + "events-source:" + name, position}, 0ms);
}

bool RedisEventLog::hold_source(const std::string& name, const std::string& holder,
                                std::chrono::milliseconds lease)
{
    const auto key = prefix_ + "events-source-lease:" + name;
    const auto ms = std::to_string(std::max(lease, 1ms).count());
    const auto granted = execute_({"SET", key, holder, "NX", "PX", ms}, 0ms);
    if (granted == "OK" || granted == true)
        return true;
    // Renew atomically: a previous owner must never extend or overwrite its successor.
    const auto renewed = execute_({"EVAL",
                                   "if redis.call('GET',KEYS[1])==ARGV[1] then "
                                   "return redis.call('PEXPIRE',KEYS[1],ARGV[2]) else return 0 end",
                                   "1", key, holder, ms},
                                  0ms);
    return renewed == 1 || renewed == true;
}

} // namespace fastmcpp::server
