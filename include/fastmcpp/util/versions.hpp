#pragma once
/// @file versions.hpp
/// @brief Component-version comparison and deduplication helpers.
///
/// PEP 440 versions sort before arbitrary labels. Unversioned components sort first.

#include <algorithm>
#include <cctype>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fastmcpp::util::versions
{

/// Strip a leading "v" prefix (e.g. "v1.2" -> "1.2").
inline std::string normalize_version(std::string v)
{
    if (v.size() > 1 && (v.front() == 'v' || v.front() == 'V') &&
        std::isdigit(static_cast<unsigned char>(v[1])))
        v.erase(0, 1);
    return v;
}

/// Compare two version strings.
/// Returns -1 if a < b, 0 if equal, 1 if a > b. None (nullopt) sorts strictly
/// below any concrete version.
int compare(const std::optional<std::string>& a, const std::optional<std::string>& b);

/// Break equivalent version ties by spelling, independently of registration order.
inline bool newer(const std::optional<std::string>& a, const std::optional<std::string>& b)
{
    const auto order = compare(a, b);
    return order > 0 || (order == 0 && a > b);
}

/// Versions to match: exactly `eq` when set (gte/lt are then ignored), else
/// the range [gte, lt).
struct VersionSpec
{
    std::optional<std::string> gte;
    std::optional<std::string> lt;
    std::optional<std::string> eq;

    /// Whether @p version satisfies the spec. An unversioned component matches
    /// only when @p match_none is set.
    bool matches(const std::optional<std::string>& version, bool match_none = true) const
    {
        if (!version)
            return match_none;
        if (eq)
            return compare(version, eq) == 0;
        if (gte && compare(version, gte) < 0)
            return false;
        if (lt && compare(version, lt) >= 0)
            return false;
        return true;
    }
};

/// Deduplicated entry: the winning component plus the sorted list of
/// available versions that mapped to its key (descending).
template <typename T>
struct DedupedEntry
{
    T item;
    std::vector<std::string> available_versions;
};

/// Group `items` by `key_fn(item)`, keep only the highest-version entry per
/// group, and report the list of available concrete versions for each group
/// (descending).
template <typename T, typename KeyFn, typename VersionFn>
std::vector<DedupedEntry<T>> dedupe_with_versions(const std::vector<T>& items, KeyFn key_fn,
                                                  VersionFn version_fn)
{
    // Preserve first-seen order of keys for stable output.
    std::vector<std::string> key_order;
    std::unordered_map<std::string, std::vector<size_t>> by_key;
    by_key.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i)
    {
        std::string k = key_fn(items[i]);
        auto [it, inserted] = by_key.emplace(k, std::vector<size_t>{});
        if (inserted)
            key_order.push_back(k);
        it->second.push_back(i);
    }

    std::vector<DedupedEntry<T>> result;
    result.reserve(by_key.size());
    for (const auto& key : key_order)
    {
        const auto& indices = by_key.at(key);
        size_t winner_idx = indices.front();
        for (size_t i : indices)
            if (newer(version_fn(items[i]), version_fn(items[winner_idx])))
                winner_idx = i;

        std::vector<std::string> versions;
        versions.reserve(indices.size());
        for (size_t i : indices)
        {
            auto v = version_fn(items[i]);
            if (v)
                versions.push_back(*v);
        }
        if (!versions.empty())
        {
            std::sort(versions.begin(), versions.end(),
                      [](const std::string& a, const std::string& b) { return newer(a, b); });
        }

        versions.erase(std::unique(versions.begin(), versions.end()), versions.end());
        result.push_back(DedupedEntry<T>{items[winner_idx], std::move(versions)});
    }
    return result;
}

} // namespace fastmcpp::util::versions
