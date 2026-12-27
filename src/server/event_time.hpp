#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>

namespace fastmcpp::server::event_detail
{
// datetime.isoformat() of a UTC time: microseconds only when non-zero.
inline std::string isoformat_utc(double epoch)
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

} // namespace fastmcpp::server::event_detail
