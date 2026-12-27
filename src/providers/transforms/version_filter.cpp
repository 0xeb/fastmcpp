#include "fastmcpp/providers/transforms/version_filter.hpp"

#include "fastmcpp/util/versions.hpp"

namespace fastmcpp::providers::transforms
{

VersionFilter::VersionFilter(std::optional<std::string> version_gte,
                             std::optional<std::string> version_lt, bool include_unversioned)
    : version_gte_(std::move(version_gte)), version_lt_(std::move(version_lt)),
      include_unversioned_(include_unversioned)
{
    if (!version_gte_ && !version_lt_)
        throw ValidationError("At least one of version_gte/version_lt must be set");
}

VersionFilter::VersionFilter(std::string version_gte)
    : version_gte_(std::move(version_gte)), include_unversioned_(true)
{
}

bool VersionFilter::matches(const std::optional<std::string>& version) const
{
    // Unversioned components pass range filters by default.
    // When include_unversioned is false, unversioned components are excluded.
    if (!version)
        return include_unversioned_;
    if (version_gte_ && util::versions::compare(*version, *version_gte_) < 0)
        return false;
    if (version_lt_ && util::versions::compare(*version, *version_lt_) >= 0)
        return false;
    return true;
}

std::vector<tools::Tool> VersionFilter::list_tools(const ListToolsNext& call_next) const
{
    std::vector<tools::Tool> filtered;
    for (const auto& tool : call_next())
        if (matches(tool.version()))
            filtered.push_back(tool);
    return filtered;
}

std::optional<tools::Tool> VersionFilter::get_tool(const std::string& name,
                                                   const GetToolNext& call_next) const
{
    auto tool = call_next(name);
    if (!tool || !matches(tool->version()))
        return std::nullopt;
    return tool;
}

std::vector<resources::Resource>
VersionFilter::list_resources(const ListResourcesNext& call_next) const
{
    std::vector<resources::Resource> filtered;
    for (const auto& resource : call_next())
        if (matches(resource.version))
            filtered.push_back(resource);
    return filtered;
}

std::optional<resources::Resource>
VersionFilter::get_resource(const std::string& uri, const GetResourceNext& call_next) const
{
    auto resource = call_next(uri);
    if (!resource || !matches(resource->version))
        return std::nullopt;
    return resource;
}

std::vector<resources::ResourceTemplate>
VersionFilter::list_resource_templates(const ListResourceTemplatesNext& call_next) const
{
    std::vector<resources::ResourceTemplate> filtered;
    for (const auto& templ : call_next())
        if (matches(templ.version))
            filtered.push_back(templ);
    return filtered;
}

std::optional<resources::ResourceTemplate>
VersionFilter::get_resource_template(const std::string& uri,
                                     const GetResourceTemplateNext& call_next) const
{
    auto templ = call_next(uri);
    if (!templ || !matches(templ->version))
        return std::nullopt;
    return templ;
}

std::vector<prompts::Prompt> VersionFilter::list_prompts(const ListPromptsNext& call_next) const
{
    std::vector<prompts::Prompt> filtered;
    for (const auto& prompt : call_next())
        if (matches(prompt.version))
            filtered.push_back(prompt);
    return filtered;
}

std::optional<prompts::Prompt> VersionFilter::get_prompt(const std::string& name,
                                                         const GetPromptNext& call_next) const
{
    auto prompt = call_next(name);
    if (!prompt || !matches(prompt->version))
        return std::nullopt;
    return prompt;
}

} // namespace fastmcpp::providers::transforms
