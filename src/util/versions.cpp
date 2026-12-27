#include "fastmcpp/util/versions.hpp"

#include <string_view>
#include <tuple>

namespace fastmcpp::util::versions
{
namespace
{
// Compare arbitrary-size nonnegative integers by digit count and spelling.
using Number = std::pair<std::size_t, std::string>;
Number number(std::string_view digits)
{
    digits.remove_prefix(std::min(digits.size(), digits.find_first_not_of('0')));
    return {digits.size(), std::string(digits)};
}

struct Version
{
    Number epoch;
    std::vector<Number> release;
    int phase = 4; // dev-only, alpha, beta, rc, final
    Number pre;
    std::optional<Number> post;
    bool no_dev = true;
    Number dev;
    std::vector<std::tuple<bool, Number, std::string>> local;

    auto key() const
    {
        return std::tie(epoch, release, phase, pre, post, no_dev, dev, local);
    }
};

std::optional<Version> parse(std::string text)
{
    for (char& c : text)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    std::string_view s(text);
    constexpr auto whitespace = " \r\n\t\f\v";
    s.remove_prefix(std::min(s.size(), s.find_first_not_of(whitespace)));
    s = s.substr(0, s.find_last_not_of(whitespace) + 1);
    auto consume = [&](std::string_view prefix)
    {
        if (s.substr(0, prefix.size()) != prefix)
            return false;
        s.remove_prefix(prefix.size());
        return true;
    };
    auto sep = [&] { return consume(".") || consume("-") || consume("_"); };
    auto digits = [&]
    {
        auto part = s.substr(0, s.find_first_not_of("0123456789"));
        s.remove_prefix(part.size());
        return part;
    };
    while (consume("v"))
    {
    }
    Version v;
    auto first = digits();
    if (first.empty())
        return std::nullopt;
    if (consume("!"))
    {
        v.epoch = number(first);
        first = digits();
        if (first.empty())
            return std::nullopt;
    }
    v.release.push_back(number(first));
    while (s.size() > 1 && s[0] == '.' && s[1] >= '0' && s[1] <= '9')
    {
        s.remove_prefix(1);
        v.release.push_back(number(digits()));
    }
    while (!v.release.empty() && v.release.back().first == 0)
        v.release.pop_back();

    auto tag = [&](std::initializer_list<std::string_view> labels, Number& n)
    {
        const auto start = s;
        sep();
        for (auto label : labels)
            if (consume(label))
            {
                sep();
                n = number(digits());
                return true;
            }
        s = start;
        return false;
    };
    if (tag({"alpha", "a"}, v.pre))
        v.phase = 1;
    else if (tag({"beta", "b"}, v.pre))
        v.phase = 2;
    else if (tag({"preview", "pre", "rc", "c"}, v.pre))
        v.phase = 3;
    Number post;
    if (s.size() > 1 && s[0] == '-' && s[1] >= '0' && s[1] <= '9')
    {
        s.remove_prefix(1);
        v.post = number(digits());
    }
    else if (tag({"post", "rev", "r"}, post))
        v.post = post;
    if (tag({"dev"}, v.dev))
    {
        v.no_dev = false;
        if (!v.post && v.phase == 4)
            v.phase = 0;
    }
    if (consume("+"))
    {
        do
        {
            auto part = s.substr(0, s.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyz"));
            if (part.empty())
                return std::nullopt;
            s.remove_prefix(part.size());
            if (part.find_first_not_of("0123456789") == std::string_view::npos)
                v.local.emplace_back(true, number(part), "");
            else
                v.local.emplace_back(false, Number{}, std::string(part));
        } while (sep());
    }
    if (!s.empty())
        return std::nullopt;
    return v;
}
} // namespace

int compare(const std::optional<std::string>& a, const std::optional<std::string>& b)
{
    if (a == b)
        return 0;
    if (!a || !b)
        return a ? 1 : -1;
    const auto left = parse(*a), right = parse(*b);
    if (left && right)
        return left->key() < right->key() ? -1 : (left->key() == right->key() ? 0 : 1);
    if (left || right)
        return left ? -1 : 1;
    return *a < *b ? -1 : 1;
}
} // namespace fastmcpp::util::versions
