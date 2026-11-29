#include "../internal/pyjson.hpp"
#include "../internal/pystr.hpp"
#include "builtin.hpp"
#include "fastmcpp/apps/app.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/util/linear_regex.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <set>
#include <stdexcept>
#include <variant>

namespace fastmcpp::apps
{

namespace pyjson = internal::pyjson;
using OJ = pyjson::OrderedJson;
using prefab::Component;
using namespace detail;

namespace
{

using Type = FormField::Type;

OJ to_oj(const Json& value)
{
    return OJ::parse(value.dump());
}

// ---------------------------------------------------------------------------
// Text helpers
// ---------------------------------------------------------------------------

std::size_t char_count(const std::string& text)
{
    std::size_t n = 0;
    for (const char c : text)
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
            ++n;
    return n;
}

// Decode the code point at @p i (advancing it); invalid bytes decode as
// themselves.
char32_t next_cp(const std::string& s, std::size_t& i)
{
    const unsigned char c = static_cast<unsigned char>(s[i]);
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (i + extra >= s.size() + (extra ? 0 : 1) && extra)
        extra = 0;
    char32_t cp = extra == 0 ? c : extra == 1 ? (c & 0x1F) : extra == 2 ? (c & 0x0F) : (c & 0x07);
    ++i;
    for (int k = 0; k < extra && i < s.size(); ++k, ++i)
        cp = (cp << 6) | (static_cast<unsigned char>(s[i]) & 0x3F);
    return cp;
}

bool is_white_space(char32_t cp)
{
    return (cp >= 0x09 && cp <= 0x0D) || cp == 0x20 || cp == 0x85 || cp == 0xA0 || cp == 0x1680 ||
           (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F ||
           cp == 0x205F || cp == 0x3000;
}

std::string trim(const std::string& s)
{
    std::size_t begin = 0;
    while (begin < s.size())
    {
        std::size_t next = begin;
        if (!is_white_space(next_cp(s, next)))
            break;
        begin = next;
    }
    std::size_t end = begin;
    std::size_t i = begin;
    while (i < s.size())
    {
        const char32_t cp = next_cp(s, i);
        if (!is_white_space(cp))
            end = i;
    }
    return s.substr(begin, end - begin);
}

bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

// Digits with single underscores between them; returns the digits.
std::optional<std::string> underscored_digits(std::string_view text)
{
    if (text.empty() || !is_digit(text.front()) || !is_digit(text.back()))
        return std::nullopt;
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '_')
        {
            if (!is_digit(text[i - 1]) || !is_digit(text[i + 1]))
                return std::nullopt;
            continue;
        }
        if (!is_digit(text[i]))
            return std::nullopt;
        out.push_back(text[i]);
    }
    return out;
}

// A decimal digit string (with sign) as an int, big when it overflows.
OJ int_from_digits(bool negative, std::string digits)
{
    const auto nz = digits.find_first_not_of('0');
    digits = nz == std::string::npos ? "0" : digits.substr(nz);
    const std::string text = (negative && digits != "0" ? "-" : "") + digits;
    std::int64_t i64 = 0;
    if (auto r = std::from_chars(text.data(), text.data() + text.size(), i64);
        r.ec == std::errc() && r.ptr == text.data() + text.size())
        return OJ(i64);
    std::uint64_t u64 = 0;
    if (auto r = std::from_chars(text.data(), text.data() + text.size(), u64);
        r.ec == std::errc() && r.ptr == text.data() + text.size())
        return OJ(u64);
    return OJ::binary(std::vector<std::uint8_t>(text.begin(), text.end()), pyjson::kBigIntSubtype);
}

std::optional<OJ> parse_int_text(const std::string& raw)
{
    std::string s = trim(raw);
    bool negative = false;
    std::string_view v = s;
    if (!v.empty() && (v[0] == '+' || v[0] == '-'))
    {
        negative = v[0] == '-';
        v.remove_prefix(1);
    }
    const auto dot = v.find('.');
    if (dot != std::string_view::npos)
    {
        const std::string_view frac = v.substr(dot + 1);
        if (frac.empty() || frac.find_first_not_of('0') != std::string_view::npos)
            return std::nullopt;
        v = v.substr(0, dot);
    }
    auto digits = underscored_digits(v);
    if (!digits)
        return std::nullopt;
    return int_from_digits(negative, *digits);
}

std::optional<double> parse_float_text(const std::string& raw)
{
    const std::string s = trim(raw);
    std::string_view v = s;
    std::string sign;
    if (!v.empty() && (v[0] == '+' || v[0] == '-'))
    {
        sign = v[0] == '-' ? "-" : "";
        v.remove_prefix(1);
    }
    std::string lowered(v);
    for (auto& c : lowered)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lowered == "inf" || lowered == "infinity")
        return sign == "-" ? -std::numeric_limits<double>::infinity()
                           : std::numeric_limits<double>::infinity();
    if (lowered == "nan")
        return std::numeric_limits<double>::quiet_NaN();
    std::string_view mantissa = v;
    std::string_view exponent;
    const auto e = lowered.find('e');
    if (e != std::string::npos)
    {
        mantissa = v.substr(0, e);
        exponent = v.substr(e + 1);
    }
    std::string number = sign;
    const auto dot = mantissa.find('.');
    const std::string_view whole = mantissa.substr(0, dot);
    const std::string_view frac =
        dot == std::string_view::npos ? std::string_view() : mantissa.substr(dot + 1);
    if (whole.empty() && frac.empty())
        return std::nullopt;
    if (!whole.empty())
    {
        auto d = underscored_digits(whole);
        if (!d)
            return std::nullopt;
        number += *d;
    }
    else
    {
        number += "0";
    }
    if (dot != std::string_view::npos)
    {
        number += ".";
        if (!frac.empty())
        {
            auto d = underscored_digits(frac);
            if (!d)
                return std::nullopt;
            number += *d;
        }
    }
    if (e != std::string::npos)
    {
        std::string_view ev = exponent;
        number += "e";
        if (!ev.empty() && (ev[0] == '+' || ev[0] == '-'))
        {
            number += ev[0];
            ev.remove_prefix(1);
        }
        auto d = underscored_digits(ev);
        if (!d)
            return std::nullopt;
        number += *d;
    }
    return std::strtod(number.c_str(), nullptr);
}

// A number as the constraint messages show it: positional, integral values
// without a fraction.
std::string format_bound(const Json& bound)
{
    if (bound.is_number_integer())
        return bound.dump();
    const double v = bound.get<double>();
    if (!std::isfinite(v))
        return std::isnan(v) ? "NaN" : (v < 0 ? "-Infinity" : "Infinity");
    if (v == 0)
        return "0";
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::scientific);
    const std::string sci(buf, r.ptr);
    const bool neg = sci[0] == '-';
    const auto epos = sci.find('e');
    std::string digits;
    for (std::size_t i = neg ? 1 : 0; i < epos; ++i)
        if (sci[i] != '.')
            digits.push_back(sci[i]);
    while (digits.size() > 1 && digits.back() == '0')
        digits.pop_back();
    const int decpt = std::stoi(sci.substr(epos + 1)) + 1;
    std::string out = neg ? "-" : "";
    const int n = static_cast<int>(digits.size());
    if (decpt <= 0)
        out += "0." + std::string(static_cast<std::size_t>(-decpt), '0') + digits;
    else if (decpt >= n)
        out += digits + std::string(static_cast<std::size_t>(decpt - n), '0');
    else
        out += digits.substr(0, decpt) + "." + digits.substr(decpt);
    return out;
}

std::string plural(std::size_t n, const char* word)
{
    return std::to_string(n) + " " + word + (n == 1 ? "" : "s");
}

double number_of(const OJ& value)
{
    if (value.is_binary())
    {
        const auto& bytes = value.get_binary();
        return std::strtod(std::string(bytes.begin(), bytes.end()).c_str(), nullptr);
    }
    return value.get<double>();
}

// ---------------------------------------------------------------------------
// Dates and times
// ---------------------------------------------------------------------------

struct Date
{
    int year = 1970, month = 1, day = 1;
};

struct Time
{
    int hour = 0, minute = 0, second = 0, micro = 0;
    std::optional<int> offset;
};

bool is_leap(int y)
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

int days_in_month(int y, int m)
{
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && is_leap(y) ? 29 : days[m - 1];
}

bool digits_at(std::string_view s, std::size_t pos, std::size_t count, int& out)
{
    if (pos + count > s.size())
        return false;
    out = 0;
    for (std::size_t i = pos; i < pos + count; ++i)
    {
        if (!is_digit(s[i]))
            return false;
        out = out * 10 + (s[i] - '0');
    }
    return true;
}

// The date at the start of @p s; an error reason or empty.
std::string parse_date_prefix(std::string_view s, Date& d)
{
    if (s.size() < 10)
        return "input is too short";
    if (!digits_at(s, 0, 4, d.year))
        return "invalid character in year";
    if (s[4] != '-')
        return "invalid date separator, expected `-`";
    if (!digits_at(s, 5, 2, d.month))
        return "invalid character in month";
    if (s[7] != '-')
        return "invalid date separator, expected `-`";
    if (!digits_at(s, 8, 2, d.day))
        return "invalid character in day";
    if (d.month < 1 || d.month > 12)
        return "month value is outside expected range of 1-12";
    if (d.day < 1 || d.day > days_in_month(d.year, d.month))
        return "day value is outside expected range";
    return {};
}

std::string parse_time(std::string_view b, Time& t)
{
    if (b.size() < 5)
        return "input is too short";
    if (!digits_at(b, 0, 2, t.hour))
        return "invalid character in hour";
    if (b[2] != ':')
        return "invalid time separator, expected `:`";
    if (!digits_at(b, 3, 2, t.minute))
        return "invalid character in minute";
    std::size_t i = 5;
    if (i < b.size() && b[i] == ':')
    {
        if (!digits_at(b, 6, 2, t.second))
            return "invalid character in second";
        i = 8;
        if (i < b.size() && (b[i] == '.' || b[i] == ','))
        {
            ++i;
            std::size_t n = 0;
            int micro = 0;
            while (i < b.size() && is_digit(b[i]))
            {
                if (n < 6)
                    micro = micro * 10 + (b[i] - '0');
                ++n;
                ++i;
            }
            if (n == 0)
                return "second fraction digits missing after `.`";
            for (std::size_t k = std::min<std::size_t>(n, 6); k < 6; ++k)
                micro *= 10;
            t.micro = micro;
        }
    }
    if (t.hour > 23)
        return "hour value is outside expected range of 0-23";
    if (t.minute > 59)
        return "minute value is outside expected range of 0-59";
    if (t.second > 59)
        return "second value is outside expected range of 0-59";
    if (i < b.size())
    {
        const char c = b[i];
        if (c == 'Z' || c == 'z')
        {
            t.offset = 0;
            ++i;
        }
        else if (c == '+' || c == '-')
        {
            const int sign = c == '-' ? -1 : 1;
            ++i;
            int h = 0, m = 0;
            if (!digits_at(b, i, 2, h))
                return "invalid timezone hour";
            i += 2;
            if (i < b.size() && b[i] == ':')
                ++i;
            if (!digits_at(b, i, 2, m))
                return "invalid timezone minute";
            i += 2;
            if (m > 59)
                return "timezone minute value is outside expected range of 0-59";
            const int total = h * 3600 + m * 60;
            if (total >= 86400)
                return "timezone offset must be less than 24 hours";
            t.offset = sign * total;
        }
        else
        {
            return "invalid timezone sign";
        }
    }
    if (i < b.size())
        return "unexpected extra characters at the end of the input";
    return {};
}

std::string parse_datetime(std::string_view s, Date& d, Time& t)
{
    if (auto err = parse_date_prefix(s, d); !err.empty())
        return err;
    if (s.size() <= 10 || (s[10] != 'T' && s[10] != 't' && s[10] != ' ' && s[10] != '_'))
        return "invalid datetime separator, expected `T`, `t`, `_` or space";
    return parse_time(s.substr(11), t);
}

// A unix timestamp in seconds or (beyond 2e10 in magnitude) milliseconds.
struct Stamp
{
    long long seconds = 0;
    int micro = 0;
};

constexpr long long kMaxStamp = 253402300799LL;
constexpr long long kMinStamp = -62167219200LL;

std::string stamp_from(double ts, Stamp& out)
{
    if (std::isnan(ts))
        return "NaN values not permitted";
    if (std::fabs(ts) > 2e10)
        ts /= 1000;
    if (ts > static_cast<double>(kMaxStamp) + 1)
        return "dates after 9999 are not supported as unix timestamps";
    if (ts < static_cast<double>(kMinStamp) - 1)
        return "dates before 0000 are not supported as unix timestamps";
    double whole = std::floor(ts);
    long long micro = std::llround((ts - whole) * 1e6);
    if (micro >= 1000000)
    {
        whole += 1;
        micro -= 1000000;
    }
    out.seconds = static_cast<long long>(whole);
    out.micro = static_cast<int>(micro);
    if (out.seconds > kMaxStamp)
        return "dates after 9999 are not supported as unix timestamps";
    if (out.seconds < kMinStamp)
        return "dates before 0000 are not supported as unix timestamps";
    return {};
}

std::string stamp_from(long long ts, Stamp& out)
{
    if (ts > 20000000000LL || ts < -20000000000LL)
    {
        long long q = ts / 1000, r = ts % 1000;
        if (r < 0)
        {
            r += 1000;
            q -= 1;
        }
        out.seconds = q;
        out.micro = static_cast<int>(r * 1000);
    }
    else
    {
        out.seconds = ts;
        out.micro = 0;
    }
    if (out.seconds > kMaxStamp)
        return "dates after 9999 are not supported as unix timestamps";
    if (out.seconds < kMinStamp)
        return "dates before 0000 are not supported as unix timestamps";
    return {};
}

// A JSON number or numeric string as a timestamp; nullopt when @p value is
// neither (the error is set when it is one out of range).
std::optional<Stamp> numeric_stamp(const Json& value, std::string& error)
{
    Stamp stamp;
    if (value.is_number_integer())
    {
        if (value.is_number_unsigned() &&
            value.get<std::uint64_t>() >
                static_cast<std::uint64_t>(std::numeric_limits<long long>::max()))
            error = "dates after 9999 are not supported as unix timestamps";
        else
            error = stamp_from(value.get<long long>(), stamp);
        return stamp;
    }
    if (value.is_number_float())
    {
        error = stamp_from(value.get<double>(), stamp);
        return stamp;
    }
    if (!value.is_string())
        return std::nullopt;
    const std::string& s = value.get_ref<const std::string&>();
    std::string_view v = s;
    if (!v.empty() && (v[0] == '+' || v[0] == '-'))
        v.remove_prefix(1);
    const auto dot = v.find('.');
    const std::string_view whole = v.substr(0, dot);
    const std::string_view frac = dot == std::string_view::npos ? "" : v.substr(dot + 1);
    auto all_digits = [](std::string_view t)
    { return std::all_of(t.begin(), t.end(), [](char c) { return is_digit(c); }); };
    if (!all_digits(whole) || !all_digits(frac) || (whole.empty() && frac.empty()))
        return std::nullopt;
    if (dot == std::string_view::npos)
    {
        long long i = 0;
        const char* first = s.data() + (s[0] == '+' ? 1 : 0);
        auto r = std::from_chars(first, s.data() + s.size(), i);
        if (r.ec != std::errc() || r.ptr != s.data() + s.size())
            return std::nullopt;
        error = stamp_from(i, stamp);
        return stamp;
    }
    error = stamp_from(std::strtod(s.c_str(), nullptr), stamp);
    return stamp;
}

void civil_from_days(long long z, Date& d)
{
    z += 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const long long doe = z - era * 146097;
    const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long long y = yoe + era * 400;
    const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const long long mp = (5 * doy + 2) / 153;
    d.day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    d.month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    d.year = static_cast<int>(y + (d.month <= 2 ? 1 : 0));
}

void split_stamp(const Stamp& stamp, Date& d, Time& t)
{
    long long days = stamp.seconds / 86400;
    long long rem = stamp.seconds % 86400;
    if (rem < 0)
    {
        rem += 86400;
        days -= 1;
    }
    civil_from_days(days, d);
    t.hour = static_cast<int>(rem / 3600);
    t.minute = static_cast<int>(rem % 3600 / 60);
    t.second = static_cast<int>(rem % 60);
    t.micro = stamp.micro;
    t.offset = 0;
}

std::string format_date(const Date& d)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", d.year, d.month, d.day);
    return buf;
}

std::string format_time(const Time& t)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", t.hour, t.minute, t.second);
    std::string out = buf;
    if (t.micro)
    {
        std::snprintf(buf, sizeof(buf), ".%06d", t.micro);
        out += buf;
    }
    if (t.offset)
    {
        if (*t.offset == 0)
        {
            out += "Z";
        }
        else
        {
            const int off = std::abs(*t.offset);
            std::snprintf(buf, sizeof(buf), "%c%02d:%02d", *t.offset < 0 ? '-' : '+', off / 3600,
                          off % 3600 / 60);
            out += buf;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Field validation
// ---------------------------------------------------------------------------

struct Issue
{
    std::string type;
    std::string msg;
};

using Result = std::variant<OJ, Issue>;

Result validate_string(const Json& v)
{
    if (!v.is_string())
        return Issue{"string_type", "Input should be a valid string"};
    return OJ(v.get<std::string>());
}

Result validate_int(const Json& v)
{
    if (v.is_boolean())
        return OJ(v.get<bool>() ? 1 : 0);
    if (v.is_number_integer())
        return to_oj(v);
    if (v.is_number_float())
    {
        const double d = v.get<double>();
        if (!std::isfinite(d))
            return Issue{"finite_number", "Input should be a finite number"};
        if (d != std::floor(d))
            return Issue{"int_from_float",
                         "Input should be a valid integer, got a number with a fractional part"};
        if (std::fabs(d) >= 9223372036854775808.0)
            return Issue{"int_parsing_size",
                         "Unable to parse input string as an integer, exceeded maximum size"};
        return OJ(static_cast<std::int64_t>(d));
    }
    if (v.is_string())
    {
        if (auto parsed = parse_int_text(v.get<std::string>()))
            return *parsed;
        return Issue{"int_parsing",
                     "Input should be a valid integer, unable to parse string as an integer"};
    }
    return Issue{"int_type", "Input should be a valid integer"};
}

Result validate_float(const Json& v)
{
    if (v.is_boolean())
        return OJ(v.get<bool>() ? 1.0 : 0.0);
    if (v.is_number())
        return OJ(v.get<double>());
    if (v.is_string())
    {
        if (auto parsed = parse_float_text(v.get<std::string>()))
            return OJ(*parsed);
        return Issue{"float_parsing",
                     "Input should be a valid number, unable to parse string as a number"};
    }
    return Issue{"float_type", "Input should be a valid number"};
}

Result validate_bool(const Json& v)
{
    static const Issue parsing{"bool_parsing",
                               "Input should be a valid boolean, unable to interpret input"};
    static const Issue type{"bool_type", "Input should be a valid boolean"};
    if (v.is_boolean())
        return OJ(v.get<bool>());
    if (v.is_number_integer())
    {
        if (v == 0 || v == 1)
            return OJ(v == 1);
        return parsing;
    }
    if (v.is_number_float())
    {
        const double d = v.get<double>();
        if (d == 0 || d == 1)
            return OJ(d == 1);
        if (std::isfinite(d) && d == std::floor(d))
            return parsing;
        return type;
    }
    if (v.is_string())
    {
        std::string s = v.get<std::string>();
        for (auto& c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const char* t : {"true", "t", "yes", "y", "on", "1"})
            if (s == t)
                return OJ(true);
        for (const char* f : {"false", "f", "no", "n", "off", "0"})
            if (s == f)
                return OJ(false);
        return parsing;
    }
    return type;
}

Result validate_date(const Json& v)
{
    auto parse_error = [](const std::string& reason)
    {
        return Issue{"date_from_datetime_parsing",
                     "Input should be a valid date or datetime, " + reason};
    };
    const Issue inexact{"date_from_datetime_inexact",
                        "Datetimes provided to dates should have zero time - e.g. be exact dates"};
    auto finish = [](const Date& d) -> Result
    {
        if (d.year == 0)
            return Issue{"date_parsing",
                         "Input should be a valid date in the format YYYY-MM-DD, year 0 is out "
                         "of range"};
        return OJ(format_date(d));
    };
    if (v.is_boolean() || v.is_null() || v.is_array() || v.is_object())
        return Issue{"date_type", "Input should be a valid date"};
    if (v.is_string())
    {
        const std::string& s = v.get_ref<const std::string&>();
        Date d;
        if (parse_date_prefix(s, d).empty() && s.size() == 10)
            return finish(d);
    }
    std::string error;
    if (auto stamp = numeric_stamp(v, error))
    {
        if (!error.empty())
            return parse_error(error);
        if (stamp->micro != 0 || stamp->seconds % 86400 != 0)
            return inexact;
        Date d;
        Time t;
        split_stamp(*stamp, d, t);
        return finish(d);
    }
    const std::string& s = v.get_ref<const std::string&>();
    Date d;
    Time t;
    if (auto err = parse_datetime(s, d, t); !err.empty())
        return parse_error(err);
    if (t.hour || t.minute || t.second || t.micro)
        return inexact;
    return finish(d);
}

Result validate_time(const Json& v)
{
    auto parse_error = [](const std::string& reason)
    { return Issue{"time_parsing", "Input should be in a valid time format, " + reason}; };
    if (v.is_number())
    {
        const double d = v.get<double>();
        if (d < 0)
            return parse_error("time in seconds should be positive");
        double whole = std::floor(d);
        long long micro = std::llround((d - whole) * 1e6);
        if (micro >= 1000000)
        {
            whole += 1;
            micro -= 1000000;
        }
        if (!(whole <= 86399))
            return parse_error("numeric times may not exceed 86,399 seconds");
        const long long secs = static_cast<long long>(whole);
        Time t;
        t.hour = static_cast<int>(secs / 3600);
        t.minute = static_cast<int>(secs % 3600 / 60);
        t.second = static_cast<int>(secs % 60);
        t.micro = static_cast<int>(micro);
        t.offset = 0;
        return OJ(format_time(t));
    }
    if (!v.is_string())
        return Issue{"time_type", "Input should be a valid time"};
    Time t;
    if (auto err = parse_time(v.get_ref<const std::string&>(), t); !err.empty())
        return parse_error(err);
    return OJ(format_time(t));
}

Result validate_datetime(const Json& v)
{
    auto finish = [](const Date& d, const Time& t) -> Result
    {
        if (d.year == 0)
            return Issue{"datetime_parsing",
                         "Input should be a valid datetime, year 0 is out of range"};
        return OJ(format_date(d) + "T" + format_time(t));
    };
    if (v.is_boolean() || v.is_null() || v.is_array() || v.is_object())
        return Issue{"datetime_type", "Input should be a valid datetime"};
    std::string error;
    if (v.is_number())
    {
        auto s = numeric_stamp(v, error);
        if (!error.empty())
            return Issue{"datetime_parsing", "Input should be a valid datetime, " + error};
        Date d;
        Time t;
        split_stamp(*s, d, t);
        return finish(d, t);
    }
    const std::string& s = v.get_ref<const std::string&>();
    Date d;
    Time t;
    if (parse_datetime(s, d, t).empty())
        return finish(d, t);
    if (auto stamp = numeric_stamp(v, error))
    {
        if (!error.empty())
            return Issue{"datetime_from_date_parsing",
                         "Input should be a valid datetime or date, " + error};
        split_stamp(*stamp, d, t);
        return finish(d, t);
    }
    Date date;
    std::string err = parse_date_prefix(s, date);
    if (err.empty() && s.size() > 10)
        err = "unexpected extra characters at the end of the input";
    if (!err.empty())
        return Issue{"datetime_from_date_parsing",
                     "Input should be a valid datetime or date, " + err};
    return finish(date, Time{});
}

bool py_equal(const Json& a, const Json& b)
{
    auto numeric = [](const Json& j) { return j.is_number() || j.is_boolean(); };
    auto as_double = [](const Json& j)
    { return j.is_boolean() ? (j.get<bool>() ? 1.0 : 0.0) : j.get<double>(); };
    if (numeric(a) && numeric(b))
        return as_double(a) == as_double(b);
    return a == b;
}

Result validate_literal(const FormField& f, const Json& v)
{
    auto find = [&](auto pred) -> const Json*
    {
        for (const auto& c : f.choices)
            if (pred(c))
                return &c;
        return nullptr;
    };
    const Json* match = nullptr;
    if (v.is_string())
        match = find([&](const Json& c) { return c.is_string() && c == v; });
    else if (v.is_boolean())
    {
        match = find([&](const Json& c) { return c.is_boolean() && c == v; });
        if (!match)
            match = find([&](const Json& c) { return c.is_number() && py_equal(c, v); });
    }
    else if (v.is_number_integer())
    {
        match = find([&](const Json& c) { return c.is_number_integer() && c == v; });
        if (!match)
            match = find([&](const Json& c) { return c.is_boolean() && py_equal(c, v); });
        if (!match)
            match = find([&](const Json& c) { return c.is_number_float() && py_equal(c, v); });
    }
    else if (v.is_number_float())
    {
        match = find([&](const Json& c) { return c.is_number_float() && py_equal(c, v); });
        if (!match)
            match = find([&](const Json& c) { return c.is_boolean() && py_equal(c, v); });
        if (!match)
            match = find([&](const Json& c) { return c.is_number_integer() && py_equal(c, v); });
    }
    if (match)
        return to_oj(*match);
    std::string expected;
    for (std::size_t i = 0; i < f.choices.size(); ++i)
    {
        if (i > 0)
            expected += i + 1 == f.choices.size() ? " or " : ", ";
        expected += pyjson::repr(to_oj(f.choices[i]));
    }
    return Issue{"literal_error", "Input should be " + expected};
}

Result validate_scalar(Type type, const Json& v)
{
    switch (type)
    {
    case Type::String:
    case Type::Secret:
        return validate_string(v);
    case Type::Integer:
        return validate_int(v);
    case Type::Number:
        return validate_float(v);
    case Type::Boolean:
        return validate_bool(v);
    case Type::Date:
        return validate_date(v);
    case Type::Time:
        return validate_time(v);
    case Type::DateTime:
        return validate_datetime(v);
    case Type::Dict:
        if (!v.is_object())
            return Issue{"dict_type", "Input should be a valid dictionary"};
        return to_oj(v);
    default:
        return Issue{"string_type", "Input should be a valid string"};
    }
}

std::optional<Issue> check_numeric(const FormField& f, const OJ& value)
{
    const bool int_field = f.type == Type::Integer;
    const double x = number_of(value);
    auto cmp = [&](const Json& bound) -> int
    {
        if (int_field && bound.is_number_integer() && value.is_number_integer())
        {
            const auto a = value.get<std::int64_t>();
            const auto b = bound.get<std::int64_t>();
            return a < b ? -1 : a > b ? 1 : 0;
        }
        const double b = bound.get<double>();
        if (std::isnan(x) || std::isnan(b))
            return 2;
        return x < b ? -1 : x > b ? 1 : 0;
    };
    if (f.multiple_of)
    {
        bool ok;
        if (int_field && f.multiple_of->is_number_integer() && value.is_number_integer())
        {
            const auto m = f.multiple_of->get<std::int64_t>();
            ok = m == 0 || value.get<std::int64_t>() % m == 0;
        }
        else
        {
            const double m = f.multiple_of->get<double>();
            if (!std::isfinite(x))
            {
                ok = true;
            }
            else
            {
                const double rem = std::fabs(std::fmod(x, m));
                ok = rem <= 1e-9 || std::fabs(rem - std::fabs(m)) <= 1e-9;
            }
        }
        if (!ok)
            return Issue{"multiple_of",
                         "Input should be a multiple of " + format_bound(*f.multiple_of)};
    }
    if (f.le)
    {
        const int c = cmp(*f.le);
        if (c == 1 || c == 2)
            return Issue{"less_than_equal",
                         "Input should be less than or equal to " + format_bound(*f.le)};
    }
    if (f.lt)
    {
        const int c = cmp(*f.lt);
        if (c != -1)
            return Issue{"less_than", "Input should be less than " + format_bound(*f.lt)};
    }
    if (f.ge)
    {
        const int c = cmp(*f.ge);
        if (c == -1 || c == 2)
            return Issue{"greater_than_equal",
                         "Input should be greater than or equal to " + format_bound(*f.ge)};
    }
    if (f.gt)
    {
        const int c = cmp(*f.gt);
        if (c != 1)
            return Issue{"greater_than", "Input should be greater than " + format_bound(*f.gt)};
    }
    return std::nullopt;
}

std::optional<Issue> check_string(const FormField& f, const std::string& s)
{
    const std::size_t n = char_count(s);
    if (f.type == Type::Secret)
    {
        if (f.min_length && n < *f.min_length)
            return Issue{"too_short", "Value should have at least " +
                                          plural(*f.min_length, "item") +
                                          " after validation, not " + std::to_string(n)};
        if (f.max_length && n > *f.max_length)
            return Issue{"too_long", "Value should have at most " + plural(*f.max_length, "item") +
                                         " after validation, not " + std::to_string(n)};
        return std::nullopt;
    }
    if (f.min_length && n < *f.min_length)
        return Issue{"string_too_short",
                     "String should have at least " + plural(*f.min_length, "character")};
    if (f.max_length && n > *f.max_length)
        return Issue{"string_too_long",
                     "String should have at most " + plural(*f.max_length, "character")};
    if (f.pattern)
    {
        const auto re = util::LinearRegex::compile(*f.pattern);
        if (!re.search(s))
            return Issue{"string_pattern_mismatch",
                         "String should match pattern '" + *f.pattern + "'"};
    }
    return std::nullopt;
}

// Validate one field's value; errors go to @p errors.
std::optional<OJ> validate_field(const FormField& f, const Json& v,
                                 std::vector<pyjson::LineError>& errors)
{
    auto fail = [&](const std::string& loc, const Issue& issue, const Json& input)
    {
        errors.push_back({loc, issue.type, issue.msg, to_oj(input)});
        return std::nullopt;
    };
    if (v.is_null() && f.nullable)
        return OJ(nullptr);
    if (f.type == Type::Literal)
    {
        Result r = validate_literal(f, v);
        if (auto* issue = std::get_if<Issue>(&r))
            return fail(f.name, *issue, v);
        return std::get<OJ>(r);
    }
    if (f.type == Type::List)
    {
        if (!v.is_array())
            return fail(f.name, Issue{"list_type", "Input should be a valid list"}, v);
        OJ out = OJ::array();
        bool ok = true;
        for (std::size_t i = 0; i < v.size(); ++i)
        {
            Result r = validate_scalar(f.item_type, v[i]);
            if (auto* issue = std::get_if<Issue>(&r))
            {
                fail(f.name + "." + std::to_string(i), *issue, v[i]);
                ok = false;
            }
            else
            {
                out.push_back(std::get<OJ>(r));
            }
        }
        if (!ok)
            return std::nullopt;
        if (f.min_length && out.size() < *f.min_length)
            return fail(
                f.name,
                Issue{"too_short", "List should have at least " + plural(*f.min_length, "item") +
                                       " after validation, not " + std::to_string(out.size())},
                v);
        if (f.max_length && out.size() > *f.max_length)
            return fail(
                f.name,
                Issue{"too_long", "List should have at most " + plural(*f.max_length, "item") +
                                      " after validation, not " + std::to_string(out.size())},
                v);
        return out;
    }
    Result r = validate_scalar(f.type, v);
    if (auto* issue = std::get_if<Issue>(&r))
        return fail(f.name, *issue, v);
    OJ value = std::get<OJ>(r);
    std::optional<Issue> constraint;
    if (f.type == Type::Integer || f.type == Type::Number)
        constraint = check_numeric(f, value);
    else if (f.type == Type::String || f.type == Type::Secret)
        constraint = check_string(f, value.get<std::string>());
    if (constraint)
        return fail(f.name, *constraint, v);
    if (f.type == Type::Secret)
        return OJ(value.get<std::string>().empty() ? "" : "**********");
    return value;
}

// ---------------------------------------------------------------------------
// The form
// ---------------------------------------------------------------------------

std::string humanize(const std::string& name)
{
    std::string text = name;
    std::replace(text.begin(), text.end(), '_', ' ');
    return internal::pystr::title(text);
}

std::string py_str(const Json& value)
{
    return pyjson::str(to_oj(value));
}

std::optional<Component> field_component(const FormField& f, const Json& defaults)
{
    using namespace prefab;
    if (f.exclude)
        return std::nullopt;
    const bool required = !f.nullable && !f.default_value;
    const std::string label_text = or_default(f.title, humanize(f.name));
    const std::string placeholder = or_default(f.description, label_text);
    Json def = nullptr;
    if (defaults.is_object() && defaults.contains(f.name))
        def = defaults[f.name];
    else if (f.default_value)
        def = *f.default_value;
    const Json min_bound = f.ge ? *f.ge : f.gt ? *f.gt : Json();
    const Json max_bound = f.le ? *f.le : f.lt ? *f.lt : Json();

    auto labeled = [&](Component control)
    { return Column().gap(2).add(Label(label_text, !required)).add(std::move(control)); };
    auto lengths = [&](Component& c)
    {
        if (f.min_length)
            c.set("minLength", *f.min_length);
        if (f.max_length)
            c.set("maxLength", *f.max_length);
    };

    if (f.ui.is_object() && f.ui.value("type", Json()) == "textarea")
    {
        Component area = Textarea(f.name);
        area.placeholder(placeholder);
        if (def.is_string())
            area.value(def);
        if (f.ui.contains("rows") && !f.ui["rows"].is_null())
            area.set("rows", f.ui["rows"]);
        area.required(required);
        lengths(area);
        return labeled(std::move(area));
    }
    switch (f.type)
    {
    case Type::Literal:
    {
        Component select = Select(f.name);
        select.placeholder(placeholder).required(required);
        for (const auto& choice : f.choices)
        {
            const std::string text = py_str(choice);
            select.add(SelectOption(text, humanize(text), py_equal(def, choice)));
        }
        return labeled(std::move(select));
    }
    case Type::Boolean:
        return Checkbox(f.name, label_text).value(!def.is_null() && pyjson::truthy(to_oj(def)));
    case Type::Secret:
    {
        Component input = Input(f.name, "password");
        input.placeholder(placeholder).required(required);
        lengths(input);
        return labeled(std::move(input));
    }
    case Type::Date:
    case Type::Time:
    case Type::DateTime:
    {
        Component input = Input(f.name, f.type == Type::Date   ? "date"
                                        : f.type == Type::Time ? "time"
                                                               : "datetime-local");
        if (def.is_string())
            input.value(def);
        input.required(required);
        return labeled(std::move(input));
    }
    case Type::Integer:
    case Type::Number:
    {
        Component input = Input(f.name, "number");
        input.placeholder(placeholder);
        if (!def.is_null())
            input.value(py_str(def));
        input.required(required);
        if (!min_bound.is_null())
            input.set("min", min_bound.get<double>());
        if (!max_bound.is_null())
            input.set("max", max_bound.get<double>());
        if (f.multiple_of)
            input.set("step", f.multiple_of->get<double>());
        return labeled(std::move(input));
    }
    case Type::List:
    case Type::Dict:
        return std::nullopt;
    default:
        break;
    }
    const std::string lowered = internal::pystr::lower(f.name);
    auto has = [&](const char* part) { return lowered.find(part) != std::string::npos; };
    std::string input_type = "text";
    if (has("email"))
        input_type = "email";
    else if (has("password"))
        input_type = "password";
    else if (has("phone") || has("tel"))
        input_type = "tel";
    else if (has("url") || has("website"))
        input_type = "url";
    Component input = Input(f.name, input_type);
    input.placeholder(placeholder);
    if (def.is_string())
        input.value(def);
    input.required(required);
    lengths(input);
    if (f.pattern)
        input.set("pattern", *f.pattern);
    return labeled(std::move(input));
}

const char* kDefaultDescription =
    "Optional suggested response \xE2\x80\x94 a partial dict of form\nfield values keyed by field "
    "name. The form renders with\nthose values pre-filled so the user can confirm or edit\nrather "
    "than start from a blank form. Use this when you\nalready know (or can infer) what the answer "
    "should be.\nRequires prefab-ui>=0.19.1; silently ignored on older\nversions.";

} // namespace

// ---------------------------------------------------------------------------
// FormModel
// ---------------------------------------------------------------------------

nlohmann::ordered_json FormModel::validate(const Json& raw) const
{
    OJ data = OJ::object();
    if (raw.is_object())
        for (const auto& [key, value] : raw.items())
            data[key] = to_oj(value);
    for (const auto& f : fields)
        if (f.type == Type::Boolean && !f.nullable && !data.contains(f.name))
            data[f.name] = f.default_value ? to_oj(*f.default_value) : OJ(false);
    const Json input = Json::parse(data.dump());

    std::vector<pyjson::LineError> errors;
    OJ out = OJ::object();
    for (const auto& f : fields)
    {
        auto it = input.find(f.name);
        if (it == input.end())
        {
            if (f.default_value)
            {
                if (!f.exclude)
                    out[f.name] = to_oj(*f.default_value);
                continue;
            }
            errors.push_back({f.name, "missing", "Field required", data});
            continue;
        }
        auto value = validate_field(f, *it, errors);
        if (value && !f.exclude)
            out[f.name] = std::move(*value);
    }
    if (!errors.empty())
        throw ValidationError(pyjson::validation_error_str(name, errors));
    return out;
}

// ---------------------------------------------------------------------------
// FormInput
// ---------------------------------------------------------------------------

FormInput::FormInput(FormModel model) : FormInput(std::move(model), Options{}) {}

FormInput::FormInput(FormModel model, Options options)
    : FastMCPApp(options.name && !options.name->empty() ? *options.name : model.name),
      model_(std::move(model)), options_(std::move(options))
{
    const std::string model_name = model_.name;
    const std::string title = or_default(options_.title, model_name);
    const std::string tool_name =
        or_default(options_.tool_name, "collect_" + internal::pystr::lower(model_name));

    ToolOptions submit;
    submit.description = "Validate and process form submission.";
    submit.output_schema = Json{{"properties", {{"result", {{"type", "string"}}}}},
                                {"required", Json::array({"result"})},
                                {"type", "object"},
                                {"x-fastmcp-wrap-result", true}};
    tool(
        "submit_form", object_schema(Json{{"data", nullable_dict()}}),
        [this](const Json& raw)
        {
            const Json args =
                validate_call("submit_form", raw, {{"data", Param::Kind::OptDict, false}});
            const Json data =
                args.contains("data") && args["data"].is_object() ? args["data"] : Json::object();
            OJ validated;
            try
            {
                validated = model_.validate(data);
            }
            catch (const ValidationError& e)
            {
                throw std::runtime_error(e.what());
            }
            if (options_.on_submit)
                return Json(options_.on_submit(validated));
            return Json(pyjson::dumps(validated));
        },
        std::move(submit));

    UiOptions ui_options;
    ui_options.description = "Collect " + model_name +
                             " information from the user via a form. Call this tool when you need "
                             "the user to provide " +
                             model_name +
                             " data. The user will see a validated form. After calling this tool, "
                             "STOP and wait for the user to submit.";
    Json schema = object_schema(
        Json{{"prompt",
              {{"type", "string"}, {"description", "Tell the user what you need and why."}}},
             {"title", nullable_string("Optional heading for the form card.")},
             {"submit_text", nullable_string("Optional label for the submit button.")},
             {"default", nullable_dict(kDefaultDescription)}},
        {"prompt"});
    ui(
        tool_name, std::move(schema),
        [this, title, tool_name](const Json& raw)
        {
            using namespace prefab;
            const Json args = validate_call(tool_name, raw,
                                            {{"prompt", Param::Kind::Str, true},
                                             {"title", Param::Kind::OptStr, false},
                                             {"submit_text", Param::Kind::OptStr, false},
                                             {"default", Param::Kind::OptDict, false}});
            const std::string prompt = args["prompt"].get<std::string>();
            const std::string heading = or_default(opt_string(args, "title"), title);
            const std::string submit_text =
                or_default(opt_string(args, "submit_text"), options_.submit_text);
            Json defaults =
                args.contains("default") && args["default"].is_object() && !args["default"].empty()
                    ? args["default"]
                    : Json();

            PrefabApp app;
            app.view = Card()
                           .css("max-w-lg mx-auto")
                           .add(CardHeader().add(H3(heading)))
                           .add(CardContent().add(
                               Column().gap(4).add(Muted(prompt)).add(form(submit_text, defaults))))
                           .add(CardFooter().add(If(state("submitted")).add(Muted("Submitted."))));
            app.state = Json{{"submitted", false}};
            return app;
        },
        std::move(ui_options));
}

prefab::Component FormInput::form(const std::string& submit_text, const Json& defaults) const
{
    using namespace prefab;
    if (defaults.is_object())
    {
        std::set<std::string> unknown;
        for (const auto& [key, value] : defaults.items())
        {
            bool known = false;
            for (const auto& f : model_.fields)
                known = known || f.name == key;
            if (!known)
                unknown.insert(key);
        }
        if (!unknown.empty())
        {
            OJ names = OJ::array();
            for (const auto& n : unknown)
                names.push_back(n);
            throw std::invalid_argument("defaults contains unknown field(s) for " + model_.name +
                                        ": " + pyjson::repr(names));
        }
    }
    std::vector<Action> on_success;
    if (options_.send_message)
        on_success.push_back(SendMessage(result()));
    on_success.push_back(SetState("submitted", true));
    Component form = Form().on_submit(
        Actions(std::vector<Action>{CallTool("submit_form").on_success(Actions(on_success))}));
    for (const auto& f : model_.fields)
        if (auto c = field_component(f, defaults))
            form.add(std::move(*c));
    form.add(Button(submit_text));
    return form;
}

} // namespace fastmcpp::apps
