#include "fastmcpp/providers/transforms/visibility.hpp"

#include "fastmcpp/exceptions.hpp"

#include <algorithm>

namespace fastmcpp::providers::transforms
{

const char* to_string(ComponentKind kind)
{
    switch (kind)
    {
    case ComponentKind::Tool:
        return "tool";
    case ComponentKind::Resource:
        return "resource";
    case ComponentKind::Template:
        return "template";
    case ComponentKind::Prompt:
        return "prompt";
    }
    return "tool";
}

namespace
{
ComponentKind kind_from_string(const std::string& value)
{
    if (value == "tool")
        return ComponentKind::Tool;
    if (value == "resource")
        return ComponentKind::Resource;
    if (value == "template")
        return ComponentKind::Template;
    if (value == "prompt")
        return ComponentKind::Prompt;
    throw ValidationError("unknown component type: " + value);
}

std::string identifier_of(const ComponentRef& c)
{
    return c.uri.empty() ? c.name : c.uri;
}

Json string_set_json(const std::optional<std::set<std::string>>& values)
{
    if (!values)
        return nullptr;
    return Json(std::vector<std::string>(values->begin(), values->end()));
}

std::optional<std::set<std::string>> string_set_from(const Json& value)
{
    if (!value.is_array())
        return std::nullopt;
    std::set<std::string> out;
    for (const auto& item : value)
        if (item.is_string())
            out.insert(item.get<std::string>());
    return out;
}

ComponentFilter key_filter(const std::vector<std::string>& keys)
{
    ComponentFilter filter;
    filter.keys = std::set<std::string>(keys.begin(), keys.end());
    return filter;
}

/// The component a bare key (`tool:name` or `tool:name@v1`) names.
ComponentRef ref_from_key(const std::string& key)
{
    ComponentRef ref{ComponentKind::Tool, {}, {}, std::nullopt, {}};
    const auto colon = key.find(':');
    std::string identifier = key;
    if (colon != std::string::npos)
    {
        try
        {
            ref.kind = kind_from_string(key.substr(0, colon));
        }
        catch (const ValidationError&)
        {
        }
        identifier = key.substr(colon + 1);
    }
    const auto at = identifier.rfind('@');
    if (at != std::string::npos)
    {
        if (at + 1 < identifier.size())
            ref.version = identifier.substr(at + 1);
        identifier = identifier.substr(0, at);
    }
    if (ref.kind == ComponentKind::Resource || ref.kind == ComponentKind::Template)
        ref.uri = identifier;
    ref.name = identifier;
    return ref;
}
} // namespace

std::string ComponentRef::key() const
{
    return std::string(to_string(kind)) + ":" + identifier_of(*this) + "@" + version.value_or("");
}

ComponentRef ComponentRef::of(const tools::Tool& tool)
{
    return {ComponentKind::Tool, tool.name(), {}, tool.version(), tool.tags()};
}

ComponentRef ComponentRef::of(const resources::Resource& resource)
{
    return {ComponentKind::Resource, resource.name, resource.uri, resource.version, resource.tags};
}

ComponentRef ComponentRef::of(const resources::ResourceTemplate& templ)
{
    return {ComponentKind::Template, templ.name, templ.uri_template, templ.version, templ.tags};
}

ComponentRef ComponentRef::of(const prompts::Prompt& prompt)
{
    return {ComponentKind::Prompt, prompt.name, {}, prompt.version, prompt.tags};
}

bool ComponentFilter::matches(const ComponentRef& c) const
{
    if (match_all)
        return true;
    if (!names && !keys && !version && !components && !tags)
        return false;
    if (components && components->count(c.kind) == 0)
        return false;
    if (keys)
    {
        const std::string unversioned = std::string(to_string(c.kind)) + ":" + identifier_of(c);
        if (keys->count(c.key()) == 0 && keys->count(unversioned) == 0)
            return false;
    }
    if (names && names->count(c.name) == 0 && (c.uri.empty() || names->count(c.uri) == 0))
        return false;
    if (version && !version->matches(c.version, false))
        return false;
    if (tags)
        return std::any_of(c.tags.begin(), c.tags.end(),
                           [this](const std::string& tag) { return tags->count(tag) > 0; });
    return true;
}

Json VisibilityRule::to_json() const
{
    Json out = {{"enabled", enabled},
                {"names", string_set_json(names)},
                {"keys", string_set_json(keys)},
                {"version", nullptr},
                {"tags", tags && !tags->empty() ? string_set_json(tags) : Json(nullptr)},
                {"components", nullptr},
                {"match_all", match_all}};
    if (version)
        out["version"] = {{"gte", version->gte ? Json(*version->gte) : Json(nullptr)},
                          {"lt", version->lt ? Json(*version->lt) : Json(nullptr)},
                          {"eq", version->eq ? Json(*version->eq) : Json(nullptr)}};
    if (components && !components->empty())
    {
        Json list = Json::array();
        for (auto kind : *components)
            list.push_back(to_string(kind));
        out["components"] = list;
    }
    return out;
}

VisibilityRule VisibilityRule::from_json(const Json& value)
{
    VisibilityRule rule;
    rule.enabled = value.value("enabled", false);
    if (value.contains("names"))
        rule.names = string_set_from(value["names"]);
    if (value.contains("keys"))
        rule.keys = string_set_from(value["keys"]);
    if (value.contains("tags"))
    {
        rule.tags = string_set_from(value["tags"]);
        if (rule.tags && rule.tags->empty())
            rule.tags.reset();
    }
    if (value.contains("version") && value["version"].is_object() && !value["version"].empty())
    {
        util::versions::VersionSpec spec;
        const auto& v = value["version"];
        auto field = [&v](const char* name) -> std::optional<std::string>
        {
            if (v.contains(name) && v[name].is_string())
                return v[name].get<std::string>();
            return std::nullopt;
        };
        spec.gte = field("gte");
        spec.lt = field("lt");
        spec.eq = field("eq");
        rule.version = spec;
    }
    if (value.contains("components") && value["components"].is_array() &&
        !value["components"].empty())
    {
        std::set<ComponentKind> kinds;
        for (const auto& item : value["components"])
            if (item.is_string())
                kinds.insert(kind_from_string(item.get<std::string>()));
        rule.components = kinds;
    }
    rule.match_all = value.value("match_all", false);
    return rule;
}

bool rules_enable(const std::vector<VisibilityRule>& rules, const ComponentRef& component,
                  bool enabled)
{
    for (const auto& rule : rules)
        if (rule.matches(component))
            enabled = rule.enabled;
    return enabled;
}

void Visibility::enable(const ComponentFilter& filter, bool only)
{
    VisibilityRule rule;
    static_cast<ComponentFilter&>(rule) = filter;
    rule.enabled = true;
    std::lock_guard<std::mutex> lock(mutex_);
    if (only)
    {
        VisibilityRule all;
        all.match_all = true;
        rules_.push_back(all);
    }
    rules_.push_back(std::move(rule));
}

void Visibility::disable(const ComponentFilter& filter)
{
    VisibilityRule rule;
    static_cast<ComponentFilter&>(rule) = filter;
    std::lock_guard<std::mutex> lock(mutex_);
    rules_.push_back(std::move(rule));
}

void Visibility::disable(const std::vector<std::string>& keys)
{
    if (keys.empty())
        return;
    disable(key_filter(keys));
}

void Visibility::enable(const std::vector<std::string>& keys, bool only)
{
    if (keys.empty() && !only)
        return;
    enable(key_filter(keys), only);
}

void Visibility::reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    rules_.clear();
}

std::vector<VisibilityRule> Visibility::rules() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return rules_;
}

bool Visibility::is_enabled(const std::string& key) const
{
    return is_enabled(ref_from_key(key));
}

bool Visibility::is_enabled(const ComponentRef& component) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return rules_enable(rules_, component);
}

namespace
{
template <typename T>
void drop_disabled(const Visibility& visibility, std::vector<T>& items)
{
    items.erase(std::remove_if(items.begin(), items.end(), [&](const T& item)
                               { return !visibility.is_enabled(ComponentRef::of(item)); }),
                items.end());
}

template <typename T>
std::optional<T> keep_enabled(const Visibility& visibility, std::optional<T> item)
{
    if (item && !visibility.is_enabled(ComponentRef::of(*item)))
        return std::nullopt;
    return item;
}
} // namespace

std::vector<tools::Tool> Visibility::list_tools(const ListToolsNext& call_next) const
{
    auto tools = call_next();
    drop_disabled(*this, tools);
    return tools;
}

std::optional<tools::Tool> Visibility::get_tool(const std::string& name,
                                                const GetToolNext& call_next) const
{
    return keep_enabled(*this, call_next(name));
}

std::vector<resources::Resource>
Visibility::list_resources(const ListResourcesNext& call_next) const
{
    auto resources = call_next();
    drop_disabled(*this, resources);
    return resources;
}

std::optional<resources::Resource> Visibility::get_resource(const std::string& uri,
                                                            const GetResourceNext& call_next) const
{
    return keep_enabled(*this, call_next(uri));
}

std::vector<resources::ResourceTemplate>
Visibility::list_resource_templates(const ListResourceTemplatesNext& call_next) const
{
    auto templates = call_next();
    drop_disabled(*this, templates);
    return templates;
}

std::optional<resources::ResourceTemplate>
Visibility::get_resource_template(const std::string& uri,
                                  const GetResourceTemplateNext& call_next) const
{
    return keep_enabled(*this, call_next(uri));
}

std::vector<prompts::Prompt> Visibility::list_prompts(const ListPromptsNext& call_next) const
{
    auto prompts = call_next();
    drop_disabled(*this, prompts);
    return prompts;
}

std::optional<prompts::Prompt> Visibility::get_prompt(const std::string& name,
                                                      const GetPromptNext& call_next) const
{
    return keep_enabled(*this, call_next(name));
}

} // namespace fastmcpp::providers::transforms
