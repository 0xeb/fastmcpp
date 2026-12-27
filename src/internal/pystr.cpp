#include "pystr.hpp"

#include "case_tables.inc"
#include "fold_tables.inc"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <vector>

namespace fastmcpp::internal::pystr
{

namespace
{
using case_tables::CaseMapping;

// A decoded character, or a byte that is not valid UTF-8 (stored as -1 - byte).
using Unit = std::int32_t;

template <std::size_t N>
bool in_ranges(const char32_t (&ranges)[N][2], char32_t c)
{
    std::size_t lo = 0, hi = N;
    while (lo < hi)
    {
        std::size_t mid = (lo + hi) / 2;
        if (c < ranges[mid][0])
            hi = mid;
        else if (c > ranges[mid][1])
            lo = mid + 1;
        else
            return true;
    }
    return false;
}

template <std::size_t N>
const CaseMapping* find_mapping(const CaseMapping (&table)[N], char32_t c)
{
    auto it = std::lower_bound(std::begin(table), std::end(table), c,
                               [](const CaseMapping& m, char32_t v) { return m.c < v; });
    if (it != std::end(table) && it->c == c)
        return &*it;
    return nullptr;
}

bool is_cased(Unit u)
{
    return u >= 0 && in_ranges(case_tables::kCased, static_cast<char32_t>(u));
}

bool is_case_ignorable(Unit u)
{
    return u >= 0 && in_ranges(case_tables::kCaseIgnorable, static_cast<char32_t>(u));
}

std::vector<Unit> decode(const std::string& text)
{
    std::vector<Unit> out;
    out.reserve(text.size());
    const auto* s = reinterpret_cast<const unsigned char*>(text.data());
    const std::size_t n = text.size();
    std::size_t i = 0;
    while (i < n)
    {
        unsigned char b = s[i];
        std::size_t len = 0;
        char32_t cp = 0;
        char32_t min = 0;
        if (b < 0x80)
        {
            out.push_back(b);
            ++i;
            continue;
        }
        if ((b & 0xE0) == 0xC0)
            len = 2, cp = b & 0x1F, min = 0x80;
        else if ((b & 0xF0) == 0xE0)
            len = 3, cp = b & 0x0F, min = 0x800;
        else if ((b & 0xF8) == 0xF0)
            len = 4, cp = b & 0x07, min = 0x10000;
        bool ok = len != 0 && i + len <= n;
        for (std::size_t k = 1; ok && k < len; ++k)
            if ((s[i + k] & 0xC0) != 0x80)
                ok = false;
            else
                cp = (cp << 6) | (s[i + k] & 0x3F);
        if (ok && (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)))
            ok = false;
        if (!ok)
        {
            out.push_back(-1 - static_cast<Unit>(b));
            ++i;
            continue;
        }
        out.push_back(static_cast<Unit>(cp));
        i += len;
    }
    return out;
}

void encode(Unit u, std::string& out)
{
    if (u < 0)
    {
        out.push_back(static_cast<char>(-1 - u));
        return;
    }
    auto c = static_cast<char32_t>(u);
    if (c < 0x80)
        out.push_back(static_cast<char>(c));
    else if (c < 0x800)
    {
        out.push_back(static_cast<char>(0xC0 | (c >> 6)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
    else if (c < 0x10000)
    {
        out.push_back(static_cast<char>(0xE0 | (c >> 12)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0 | (c >> 18)));
        out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
}

template <std::size_t N>
void append_mapped(const CaseMapping (&table)[N], Unit u, std::string& out)
{
    if (u >= 0)
        if (const auto* m = find_mapping(table, static_cast<char32_t>(u)))
        {
            for (unsigned k = 0; k < m->count; ++k)
                encode(static_cast<Unit>(m->mapped[k]), out);
            return;
        }
    encode(u, out);
}

// Capital sigma lowers to final sigma when a cased character precedes it and
// none follows, skipping case-ignorable characters both ways.
bool final_sigma(const std::vector<Unit>& text, std::size_t i)
{
    std::size_t j = i;
    Unit c = 0;
    bool found = false;
    while (j > 0)
    {
        c = text[--j];
        if (!is_case_ignorable(c))
        {
            found = true;
            break;
        }
    }
    if (!found || !is_cased(c))
        return false;
    for (std::size_t k = i + 1; k < text.size(); ++k)
        if (!is_case_ignorable(text[k]))
            return !is_cased(text[k]);
    return true;
}

void append_lower(const std::vector<Unit>& text, std::size_t i, std::string& out)
{
    if (text[i] == 0x3A3)
    {
        encode(final_sigma(text, i) ? 0x3C2 : 0x3C3, out);
        return;
    }
    append_mapped(case_tables::kLower, text[i], out);
}
} // namespace

std::string title(const std::string& text)
{
    const auto units = decode(text);
    std::string out;
    out.reserve(text.size());
    bool previous_is_cased = false;
    for (std::size_t i = 0; i < units.size(); ++i)
    {
        if (previous_is_cased)
            append_lower(units, i, out);
        else
            append_mapped(case_tables::kTitle, units[i], out);
        previous_is_cased = is_cased(units[i]);
    }
    return out;
}

std::string lower(const std::string& text)
{
    const auto units = decode(text);
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < units.size(); ++i)
        append_lower(units, i, out);
    return out;
}

std::string canonical_casefold(const std::string& text)
{
    using namespace case_tables;
    std::vector<Unit> units;
    for (const auto u : decode(text))
    {
        if (u >= 0xac00 && u <= 0xd7a3)
        {
            // Hangul syllables decompose algorithmically into Jamo.
            const int syllable = u - 0xac00;
            units.push_back(0x1100 + syllable / 588);
            units.push_back(0x1161 + (syllable % 588) / 28);
            if (syllable % 28)
                units.push_back(0x11a7 + syllable % 28);
            continue;
        }
        const auto* entry =
            std::lower_bound(std::begin(kFold), std::end(kFold), u,
                             [](const auto& row, Unit value) { return row[0] < value; });
        if (entry == std::end(kFold) || (*entry)[0] != u)
            units.push_back(u);
        else
            for (int i = 1; i <= 4 && (*entry)[i]; ++i)
                units.push_back((*entry)[i]);
    }
    const auto combining = [](Unit u)
    {
        auto it = std::lower_bound(std::begin(kCombining), std::end(kCombining), u,
                                   [](const auto& row, Unit value) { return row[0] < value; });
        return it != std::end(kCombining) && (*it)[0] == u ? (*it)[1] : 0;
    };
    for (auto start = units.begin(); start != units.end();)
    {
        if (!combining(*start))
        {
            ++start;
            continue;
        }
        auto end = std::find_if(start, units.end(), [&](Unit u) { return !combining(u); });
        std::stable_sort(start, end, [&](Unit a, Unit b) { return combining(a) < combining(b); });
        start = end;
    }
    std::string out;
    for (auto u : units)
        encode(u, out);
    return out;
}

std::string default_tool_title(const std::string& name)
{
    std::string spaced = name;
    std::replace(spaced.begin(), spaced.end(), '_', ' ');
    std::replace(spaced.begin(), spaced.end(), '-', ' ');
    return title(spaced);
}

} // namespace fastmcpp::internal::pystr
