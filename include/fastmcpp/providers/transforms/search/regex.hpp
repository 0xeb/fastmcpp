#pragma once

#include "fastmcpp/providers/transforms/search/base.hpp"
#include "fastmcpp/util/linear_regex.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace fastmcpp::providers::transforms::search
{

/// Search transform using regex pattern matching.
///
/// Tools are matched against their name, description, and parameter information with a
/// case-insensitive, linear-time regex engine using Rust `regex` syntax
/// (fastmcpp::util::LinearRegex). Lookarounds, backreferences and `\Z` are rejected; `\z`
/// means end of text.
///
/// Matching never backtracks, so every pattern costs time linear in the tool text. A search
/// stops after kSearchTimeBudget, including inside one tool's match, and returns the matches
/// found so far. Patterns over kMaxPatternLength characters return nothing.
class RegexSearchTransform : public BaseSearchTransform
{
  public:
    static constexpr size_t kMaxPatternLength = 1000;
    static constexpr std::chrono::milliseconds kSearchTimeBudget{1000};

    explicit RegexSearchTransform(Options opts = {}) : BaseSearchTransform(std::move(opts)) {}

    std::vector<tools::Tool> do_search(const std::vector<tools::Tool>& tools,
                                       const std::string& query) const override
    {
        if (query.size() > kMaxPatternLength)
            return {};
        const auto deadline = std::chrono::steady_clock::now() + kSearchTimeBudget;

        std::optional<util::LinearRegex> matcher;
        try
        {
            matcher.emplace(util::LinearRegex::compile("(?i)" + query));
        }
        catch (const util::LinearRegex::Error&)
        {
            return {}; // invalid or unsupported syntax
        }

        std::vector<tools::Tool> matches;
        for (const auto& tool : tools)
        {
            if (std::chrono::steady_clock::now() > deadline)
                break; // time budget spent: return the partial matches
            const auto result = matcher->search(extract_searchable_text(tool), deadline);
            if (result == util::LinearRegex::Result::Timeout)
                break;
            if (result == util::LinearRegex::Result::Match)
            {
                matches.push_back(tool);
                if (static_cast<int>(matches.size()) >= max_results())
                    break;
            }
        }
        return matches;
    }

  protected:
    SearchToolSpec search_tool_spec() const override
    {
        return {"pattern",
                "Case-insensitive regex pattern for tool names, descriptions, and parameters, up "
                "to 1000 characters; lookarounds and backreferences are not supported",
                "Search for tools matching a regex pattern.\n\nReturns matching tool definitions "
                "in the same format as list_tools.\nInvalid, unsupported, or overlong patterns "
                "return an empty list."};
    }
};

} // namespace fastmcpp::providers::transforms::search
