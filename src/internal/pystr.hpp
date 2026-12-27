#pragma once
// String case operations with the semantics of the reference runtime's
// str.title() and str.lower(), over UTF-8 text.

#include <string>

namespace fastmcpp::internal::pystr
{

/// str.title(): each character following an uncased one is titlecased, every
/// other is lowercased, using the full (multi-character) mappings and final
/// sigma. Bytes that are not valid UTF-8 pass through unchanged and count as
/// uncased.
std::string title(const std::string& text);

/// str.lower(), with the full mappings and final sigma.
std::string lower(const std::string& text);

/// Canonically decomposed, case-insensitive key for file name comparisons.
std::string canonical_casefold(const std::string& text);

/// The title a tool without one is listed with: @p name with '_' and '-'
/// replaced by spaces, then title().
std::string default_tool_title(const std::string& name);

} // namespace fastmcpp::internal::pystr
