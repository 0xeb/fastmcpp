#pragma once
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/tools/tool.hpp"
#include "fastmcpp/util/versions.hpp"

#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace fastmcpp::tools
{

class ToolManager
{
  public:
    using Version = std::optional<std::string>;
    using Registrations = std::map<Version, Tool, decltype(&util::versions::newer)>;

    void register_tool(const Tool& t)
    {
        if (t.version() && t.version()->find('@') != std::string::npos)
            throw ValidationError("Tool version cannot contain '@'");
        auto [it, added] = tools_.try_emplace(t.name(), &util::versions::newer);
        auto& entries = it->second;
        if (added)
            order_.push_back(t.name());
        else if (entries.begin()->first.has_value() != t.version().has_value())
            throw ValidationError("Cannot mix versioned and unversioned tools: " + t.name());
        entries.insert_or_assign(t.version(), t);
    }

    const Registrations& versions(const std::string& name) const
    {
        auto it = tools_.find(name);
        if (it == tools_.end())
            throw NotFoundError("tool not found: " + name);
        return it->second;
    }

    const Tool& get(const std::string& name, const Version& version = std::nullopt) const
    {
        for (const auto& [key, tool] : versions(name))
            if (!version || util::versions::compare(key, version) == 0)
                return tool;
        throw NotFoundError("tool version not found: " + name);
    }

    bool has(const std::string& name) const
    {
        return tools_.count(name) != 0;
    }

    void remove_tool(const std::string& name, const Version& version = std::nullopt)
    {
        auto it = tools_.find(name);
        if (it == tools_.end() || (version && !it->second.erase(version)))
            throw NotFoundError("tool registration not found: " + name);
        if (version && !it->second.empty())
            return;
        tools_.erase(it);
        order_.erase(std::remove(order_.begin(), order_.end(), name), order_.end());
    }

    fastmcpp::Json invoke(const std::string& name, const fastmcpp::Json& input,
                          bool enforce_timeout = true, const Version& version = std::nullopt) const
    {
        return get(name, version).invoke(input, enforce_timeout);
    }

    /// Tool names in registration order.
    std::vector<std::string> list_names() const
    {
        return order_;
    }

    fastmcpp::Json input_schema_for(const std::string& name) const
    {
        return get(name).input_schema();
    }

    /// Answer a tool's own failures (bad arguments, an unknown tool, an exception from the
    /// body) with an `isError: true` result, as the FastMCP handler does, instead of a
    /// JSON-RPC error. Applies to the handlers built from this manager. Default off.
    void set_report_tool_errors(bool on)
    {
        report_tool_errors_ = on;
    }
    bool report_tool_errors() const
    {
        return report_tool_errors_;
    }

  private:
    std::unordered_map<std::string, Registrations> tools_;
    std::vector<std::string> order_;
    bool report_tool_errors_{false};
};

} // namespace fastmcpp::tools
