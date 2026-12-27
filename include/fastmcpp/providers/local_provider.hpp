#pragma once

#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/prompts/manager.hpp"
#include "fastmcpp/providers/provider.hpp"
#include "fastmcpp/resources/manager.hpp"
#include "fastmcpp/tools/manager.hpp"

#include <iostream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fastmcpp::providers
{

enum class DuplicateBehavior
{
    Error,
    Warn,
    Replace,
    Ignore
};

class LocalProvider : public Provider
{
  public:
    explicit LocalProvider(DuplicateBehavior on_duplicate = DuplicateBehavior::Error)
        : on_duplicate_(on_duplicate)
    {
    }

    /// Add a tool to this provider.
    /// @return Pointer to the registered tool. WARNING: The returned pointer is only valid
    ///         while this provider exists and until clear() is called. Do not store this
    ///         pointer beyond the immediate use context.
    const tools::Tool* add_tool(tools::Tool tool)
    {
        const auto& name = tool.name();
        if (tools_.has(name) && tools_.versions(name).count(tool.version()) &&
            !handle_duplicate("tool:" + name))
            return &tools_.versions(name).at(tool.version());
        tools_.register_tool(tool);
        return &tools_.versions(name).at(tool.version());
    }

    void remove_tool(const std::string& name, std::optional<std::string> version = std::nullopt)
    {
        tools_.remove_tool(name, version);
    }

    void add_resource(resources::Resource resource)
    {
        const auto& uri = resource.uri;
        if (resources_.exact(uri, resource.version) && !handle_duplicate("resource:" + uri))
            return;
        resources_.register_resource(resource);
    }

    void add_template(resources::ResourceTemplate resource_template)
    {
        const auto& uri_template = resource_template.uri_template;

        if (resources_.exact_template(uri_template, resource_template.version) &&
            !handle_duplicate("resource_template:" + uri_template))
            return;
        resources_.register_template(std::move(resource_template));
    }

    const prompts::Prompt* add_prompt(prompts::Prompt prompt)
    {
        const auto& name = prompt.name;
        if (auto stored = prompts_.exact(name, prompt.version))
            if (!handle_duplicate("prompt:" + name))
                return stored;
        prompts_.register_prompt(prompt);
        return prompts_.exact(name, prompt.version);
    }

    void remove_resource(const std::string& uri, std::optional<std::string> version = std::nullopt)
    {
        resources_.remove_resource(uri, version);
    }

    void remove_template(const std::string& uri, std::optional<std::string> version = std::nullopt)
    {
        resources_.remove_template(uri, version);
    }

    void remove_prompt(const std::string& name, std::optional<std::string> version = std::nullopt)
    {
        prompts_.remove_prompt(name, version);
    }

    void clear()
    {
        tools_ = tools::ToolManager{};
        resources_ = resources::ResourceManager{};
        prompts_ = prompts::PromptManager{};
    }

    std::vector<tools::Tool> list_tools() const override
    {
        std::vector<tools::Tool> result;
        for (const auto& name : tools_.list_names())
            for (const auto& entry : tools_.versions(name))
                result.push_back(entry.second);
        return result;
    }

    std::optional<tools::Tool> get_tool(const std::string& name) const override
    {
        try
        {
            return tools_.get(name);
        }
        catch (const NotFoundError&)
        {
            return std::nullopt;
        }
    }

    std::vector<resources::Resource> list_resources() const override
    {
        return resources_.list();
    }

    std::optional<resources::Resource> get_resource(const std::string& uri) const override
    {
        try
        {
            return resources_.get(uri);
        }
        catch (const NotFoundError&)
        {
            return std::nullopt;
        }
    }

    std::vector<resources::ResourceTemplate> list_resource_templates() const override
    {
        return resources_.list_templates();
    }

    std::optional<resources::ResourceTemplate>
    get_resource_template(const std::string& uri) const override
    {
        if (auto match = resources_.match_template(uri))
            return *match->first;
        return std::nullopt;
    }

    std::vector<prompts::Prompt> list_prompts() const override
    {
        return prompts_.list();
    }

    std::optional<prompts::Prompt> get_prompt(const std::string& name) const override
    {
        try
        {
            return prompts_.get(name);
        }
        catch (const NotFoundError&)
        {
            return std::nullopt;
        }
    }

  protected:
    DuplicateBehavior on_duplicate_;
    tools::ToolManager tools_;
    resources::ResourceManager resources_;
    prompts::PromptManager prompts_;

  private:
    bool handle_duplicate(const std::string& key)
    {
        switch (on_duplicate_)
        {
        case DuplicateBehavior::Error:
            throw ValidationError("component already exists: " + key);
        case DuplicateBehavior::Warn:
            std::cerr << "fastmcpp provider duplicate: " << key << std::endl;
            return true;
        case DuplicateBehavior::Replace:
            return true;
        case DuplicateBehavior::Ignore:
            return false;
        }
        return false;
    }
};

} // namespace fastmcpp::providers
