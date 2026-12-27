#pragma once

#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/prompts/prompt.hpp"
#include "fastmcpp/providers/transforms/transform.hpp"
#include "fastmcpp/providers/transforms/visibility.hpp"
#include "fastmcpp/resources/resource.hpp"
#include "fastmcpp/resources/template.hpp"
#include "fastmcpp/tools/tool.hpp"
#include "fastmcpp/util/component_index.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace fastmcpp::server
{
class ServerExtension;
}

namespace fastmcpp::providers
{

class Provider
{
  public:
    Provider() : visibility_(std::make_shared<transforms::Visibility>()), transforms_{visibility_}
    {
    }

    virtual ~Provider() = default;

    /// Extensions this provider needs; `FastMCP::add_provider` registers each one
    /// whose identifier is not registered yet.
    virtual std::vector<std::shared_ptr<server::ServerExtension>> required_extensions() const
    {
        return {};
    }

    void add_transform(std::shared_ptr<transforms::Transform> transform)
    {
        if (!transform)
            throw ValidationError("transform cannot be null");
        const std::size_t below = transforms_.size();
        transform->on_attach([this, below]() { return list_tools_below(below); });
        transforms_.push_back(std::move(transform));
    }

    /// Whether any transform beyond the built-in visibility one was added.
    bool has_transforms() const
    {
        return transforms_.size() > 1;
    }

    void enable(const std::vector<std::string>& keys = {}, bool only = false)
    {
        visibility_->enable(keys, only);
    }

    void disable(const std::vector<std::string>& keys = {})
    {
        visibility_->disable(keys);
    }

    /// Enable the components @p filter matches (later rules override earlier
    /// ones). With @p only, everything else is disabled.
    void enable(const transforms::ComponentFilter& filter, bool only = false)
    {
        visibility_->enable(filter, only);
    }

    void disable(const transforms::ComponentFilter& filter)
    {
        visibility_->disable(filter);
    }

    void reset_visibility()
    {
        visibility_->reset();
    }

    std::vector<tools::Tool> list_tools_transformed(const util::versions::Pin& pin = {}) const
    {
        transforms::ListToolsNext chain = [this, pin]() { return list_tools_for_pin(pin); };
        for (const auto& transform : transforms_)
        {
            auto next = chain;
            chain = [transform, next]() { return transform->list_tools(next); };
        }
        auto result = chain();
        result.erase(std::remove_if(result.begin(), result.end(),
                                    [](const tools::Tool& t) { return t.is_hidden(); }),
                     result.end());
        return result;
    }

    /// The tools as the first @p count transforms leave them (hidden ones dropped).
    std::vector<tools::Tool> list_tools_below(std::size_t count) const
    {
        transforms::ListToolsNext chain = [this]() { return list_tools(); };
        for (std::size_t i = 0; i < count && i < transforms_.size(); ++i)
        {
            auto transform = transforms_[i];
            auto next = chain;
            chain = [transform, next]() { return transform->list_tools(next); };
        }
        auto result = chain();
        result.erase(std::remove_if(result.begin(), result.end(),
                                    [](const tools::Tool& t) { return t.is_hidden(); }),
                     result.end());
        return result;
    }

    std::optional<tools::Tool> get_tool_transformed(const std::string& name,
                                                    const util::versions::Pin& pin = {}) const
    {
        transforms::GetToolNext chain = [this, pin](const std::string& tool_name)
        {
            auto tool = get_tool(tool_name);
            if (!pin || !tool || util::versions::compare(tool->version(), pin) == 0)
                return tool;
            tool.reset();
            for (const auto& candidate : list_tools_for_pin(pin))
                if (candidate.name() == tool_name &&
                    util::versions::compare(candidate.version(), pin) == 0 &&
                    (!tool || util::versions::newer(candidate.version(), tool->version())))
                    tool = candidate;
            return tool;
        };
        for (const auto& transform : transforms_)
        {
            auto next = chain;
            chain = [transform, next](const std::string& tool_name)
            { return transform->get_tool(tool_name, next); };
        }
        auto tool = chain(name);
        // Lookup honours enabled state like listing does: a tool hidden by a transform
        // (ToolTransformConfig{enabled=false}) is not callable by name either.
        if (tool && tool->is_hidden())
            return std::nullopt;
        return tool;
    }

    std::vector<resources::Resource>
    list_resources_transformed(const util::versions::Pin& pin = {}) const
    {
        transforms::ListResourcesNext chain = [this, pin]() { return list_resources_for_pin(pin); };
        for (const auto& transform : transforms_)
        {
            auto next = chain;
            chain = [transform, next]() { return transform->list_resources(next); };
        }
        return chain();
    }

    std::optional<resources::Resource>
    get_resource_transformed(const std::string& uri, const util::versions::Pin& pin = {}) const
    {
        transforms::GetResourceNext chain = [this, pin](const std::string& res_uri)
        {
            return util::versions::select_variant(
                get_resource(res_uri), pin, [this, pin] { return list_resources_for_pin(pin); },
                [&](const auto& res) { return res.uri == res_uri; });
        };
        for (const auto& transform : transforms_)
        {
            auto next = chain;
            chain = [transform, next](const std::string& res_uri)
            { return transform->get_resource(res_uri, next); };
        }
        return chain(uri);
    }

    /// Whether a concrete resource exists at `uri` once every transform except visibility is
    /// applied. Together with get_resource_transformed() this tells a hidden resource apart from
    /// a missing one, so a hidden resource is not served by a template matching the same URI.
    bool has_resource_ignoring_visibility(const std::string& uri,
                                          const util::versions::Pin& pin = {}) const
    {
        transforms::GetResourceNext chain = [this, pin](const std::string& res_uri)
        {
            return util::versions::select_variant(
                get_resource(res_uri), pin, [this, pin] { return list_resources_for_pin(pin); },
                [&](const auto& res) { return res.uri == res_uri; });
        };
        for (const auto& transform : transforms_)
        {
            if (std::dynamic_pointer_cast<transforms::Visibility>(transform))
                continue;
            auto next = chain;
            chain = [transform, next](const std::string& res_uri)
            { return transform->get_resource(res_uri, next); };
        }
        return chain(uri).has_value();
    }

    std::vector<resources::ResourceTemplate>
    list_resource_templates_transformed(const util::versions::Pin& pin = {}) const
    {
        transforms::ListResourceTemplatesNext chain = [this, pin]()
        { return list_resource_templates_for_pin(pin); };
        for (const auto& transform : transforms_)
        {
            auto next = chain;
            chain = [transform, next]() { return transform->list_resource_templates(next); };
        }
        return chain();
    }

    std::optional<resources::ResourceTemplate>
    get_resource_template_transformed(const std::string& uri,
                                      const util::versions::Pin& pin = {}) const
    {
        transforms::GetResourceTemplateNext chain = [this, pin](const std::string& templ_uri)
        {
            auto direct = get_resource_template(templ_uri);
            if (!direct || !pin || direct->version == pin)
                return direct;
            auto templ = util::versions::select_variant(
                std::move(direct), pin,
                [this, pin] { return list_resource_templates_for_pin(pin); },
                [&](const auto& item) { return item.match(templ_uri).has_value(); });
            if (templ && templ->proxy)
                templ->bind_proxy_uri(templ_uri);
            return templ;
        };
        for (const auto& transform : transforms_)
        {
            auto next = chain;
            chain = [transform, next](const std::string& templ_uri)
            { return transform->get_resource_template(templ_uri, next); };
        }
        return chain(uri);
    }

    std::vector<prompts::Prompt> list_prompts_transformed(const util::versions::Pin& pin = {}) const
    {
        transforms::ListPromptsNext chain = [this, pin]() { return list_prompts_for_pin(pin); };
        for (const auto& transform : transforms_)
        {
            auto next = chain;
            chain = [transform, next]() { return transform->list_prompts(next); };
        }
        return chain();
    }

    std::optional<prompts::Prompt> get_prompt_transformed(const std::string& name,
                                                          const util::versions::Pin& pin = {}) const
    {
        transforms::GetPromptNext chain = [this, pin](const std::string& prompt_name)
        {
            return util::versions::select_variant(
                get_prompt(prompt_name), pin, [this, pin] { return list_prompts_for_pin(pin); },
                [&](const auto& prompt) { return prompt.name == prompt_name; });
        };
        for (const auto& transform : transforms_)
        {
            auto next = chain;
            chain = [transform, next](const std::string& prompt_name)
            { return transform->get_prompt(prompt_name, next); };
        }
        return chain(name);
    }

    virtual std::vector<tools::Tool> list_tools_for_pin(const util::versions::Pin&) const
    {
        return list_tools();
    }

    virtual std::vector<tools::Tool> list_tools() const
    {
        return {};
    }

    virtual std::optional<tools::Tool> get_tool(const std::string& name) const
    {
        for (const auto& tool : list_tools())
            if (tool.name() == name)
                return tool;
        return std::nullopt;
    }

    virtual std::vector<resources::Resource>
    list_resources_for_pin(const util::versions::Pin&) const
    {
        return list_resources();
    }

    virtual std::vector<resources::Resource> list_resources() const
    {
        return {};
    }

    virtual std::optional<resources::Resource> get_resource(const std::string& uri) const
    {
        for (const auto& res : list_resources())
            if (res.uri == uri)
                return res;
        return std::nullopt;
    }

    virtual std::vector<resources::ResourceTemplate>
    list_resource_templates_for_pin(const util::versions::Pin&) const
    {
        return list_resource_templates();
    }

    virtual std::vector<resources::ResourceTemplate> list_resource_templates() const
    {
        return {};
    }

    virtual std::optional<resources::ResourceTemplate>
    get_resource_template(const std::string& uri) const
    {
        for (const auto& templ : list_resource_templates())
            if (templ.match(uri))
                return templ;
        return std::nullopt;
    }

    virtual std::vector<prompts::Prompt> list_prompts_for_pin(const util::versions::Pin&) const
    {
        return list_prompts();
    }

    virtual std::vector<prompts::Prompt> list_prompts() const
    {
        return {};
    }

    virtual std::optional<prompts::Prompt> get_prompt(const std::string& name) const
    {
        for (const auto& prompt : list_prompts())
            if (prompt.name == name)
                return prompt;
        return std::nullopt;
    }

  private:
    std::shared_ptr<transforms::Visibility> visibility_;
    std::vector<std::shared_ptr<transforms::Transform>> transforms_;
};

} // namespace fastmcpp::providers
