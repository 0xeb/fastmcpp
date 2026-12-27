#pragma once
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/types.hpp"
#include "fastmcpp/util/versions.hpp"

#include <map>

namespace fastmcpp::util::versions
{
using Pin = std::optional<std::string>;

inline Pin component_pin(const Json& params)
{
    if (params.contains("_meta") && params["_meta"].contains("fastmcp"))
    {
        const auto& meta = params["_meta"]["fastmcp"];
        if (meta.contains("version") && meta["version"].is_string() &&
            !meta["version"].get_ref<const std::string&>().empty())
            return meta["version"].get<std::string>();
    }
    return std::nullopt;
}

inline bool accepts(const Pin& version, const Pin& pin)
{
    return !pin || !version || compare(version, pin) == 0;
}

inline std::vector<std::string> advertised_versions(const std::optional<Json>& meta)
{
    std::vector<std::string> result;
    if (meta && meta->contains("fastmcp"))
    {
        const auto& fm = (*meta)["fastmcp"];
        if (fm.contains("versions") && fm["versions"].is_array())
            for (const auto& v : fm["versions"])
                if (v.is_string() && !v.get_ref<const std::string&>().empty())
                    result.push_back(v.get<std::string>());
    }
    return result;
}

/// Only explicit pins can materialize a routing copy. A proxy does not know
/// older schemas and must never advertise them through a version filter.
template <class Info>
Info resolve_advertised(Info info, const Pin& pin)
{
    if (!pin || accepts(info.version, pin))
        return info;
    Pin best;
    for (const auto& version : advertised_versions(info._meta))
        if (accepts(version, pin) && newer(version, best))
            best = version;
    if (best)
        info.version = best;
    return info;
}

/// Select before transforms, so a namespace can reverse the lookup key and
/// visibility filters apply to the requested version.
template <class T, class List, class Matches>
std::optional<T> select_variant(std::optional<T> direct, const Pin& pin, List list, Matches matches)
{
    if (!pin || !direct || direct->version == pin)
        return direct;
    if (!accepts(direct->version, pin))
        direct.reset();
    for (auto& candidate : list())
        if (matches(candidate) && accepts(candidate.version, pin) &&
            (!direct || newer(candidate.version, direct->version)))
            direct = std::move(candidate);
    return direct;
}

/// Raw version keys distinguish aliases for replacement and removal. Selection
/// uses semantic version ordering with spelling as the final tie breaker.
template <class T>
class ComponentIndex
{
    using Group = std::map<Pin, T>;
    std::unordered_map<std::string, Group> groups_;
    std::vector<std::string> order_;

  public:
    void put(const std::string& key, const T& item)
    {
        if (item.version && item.version->find('@') != std::string::npos)
            throw ValidationError("Component version cannot contain '@': " + *item.version);
        auto [it, inserted] = groups_.try_emplace(key);
        if (inserted)
            order_.push_back(key);
        auto& group = it->second;
        if (!group.empty() && group.begin()->first.has_value() != item.version.has_value())
            throw ValidationError("Cannot mix versioned and unversioned components: " + key);
        group.insert_or_assign(item.version, item);
    }
    const T* exact(const std::string& key, const Pin& version) const
    {
        auto group = groups_.find(key);
        if (group == groups_.end())
            return nullptr;
        auto it = group->second.find(version);
        return it == group->second.end() ? nullptr : &it->second;
    }
    const T* find(const std::string& key, const Pin& pin = {},
                  const std::function<bool(const T&)>& allowed = {}) const
    {
        auto group = groups_.find(key);
        if (group == groups_.end())
            return nullptr;
        const T* selected = nullptr;
        for (const auto& [version, item] : group->second)
            if (accepts(version, pin) && (!allowed || allowed(item)) &&
                (!selected || newer(version, selected->version)))
                selected = &item;
        return selected;
    }
    void remove(const std::string& key, const Pin& version)
    {
        auto it = groups_.find(key);
        if (it == groups_.end() || (version && !it->second.erase(version)))
            throw NotFoundError("Component not found: " + key);
        if (!version || it->second.empty())
        {
            groups_.erase(it);
            order_.erase(std::remove(order_.begin(), order_.end(), key), order_.end());
        }
    }
    const std::vector<std::string>& names() const
    {
        return order_;
    }
    template <class F>
    void visit(F callback) const
    {
        for (const auto& key : order_)
            for (const auto& entry : groups_.at(key))
                callback(entry.second);
    }
    std::vector<T> list() const
    {
        std::vector<T> items;
        visit([&](const T& item) { items.push_back(item); });
        return items;
    }
};

template <class T, class Key>
std::vector<T> collapse(const std::vector<T>& items, Key key)
{
    std::unordered_map<std::string, std::vector<std::string>> advertised;
    for (const auto& item : items)
        if (item.version && !item.available_versions.empty())
        {
            auto& versions = advertised[key(item)];
            versions.insert(versions.end(), item.available_versions.begin(),
                            item.available_versions.end());
        }
    std::vector<T> result;
    for (auto& entry : dedupe_with_versions(items, key, [](const T& item) { return item.version; }))
    {
        if (auto it = advertised.find(key(entry.item)); it != advertised.end())
        {
            auto& versions = entry.available_versions;
            versions.insert(versions.end(), it->second.begin(), it->second.end());
            std::sort(versions.begin(), versions.end(),
                      [](const auto& a, const auto& b) { return newer(a, b); });
            versions.erase(std::unique(versions.begin(), versions.end()), versions.end());
        }
        entry.item.available_versions = std::move(entry.available_versions);
        result.push_back(std::move(entry.item));
    }
    return result;
}
} // namespace fastmcpp::util::versions
