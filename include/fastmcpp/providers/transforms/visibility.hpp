#pragma once

#include "fastmcpp/providers/transforms/transform.hpp"
#include "fastmcpp/util/versions.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace fastmcpp::providers::transforms
{

/// The kind of a component, as it appears in its key (`tool:name@version`).
enum class ComponentKind
{
    Tool,
    Resource,
    Template,
    Prompt
};

const char* to_string(ComponentKind kind);

/// The facts a visibility rule matches on.
struct ComponentRef
{
    ComponentKind kind;
    /// Tool or prompt name, resource name, or template name.
    std::string name;
    /// Resource URI or template URI template; empty for tools and prompts.
    std::string uri;
    std::optional<std::string> version;
    std::vector<std::string> tags;

    /// `<kind>:<name or URI>@<version>`, e.g. "tool:add@", "resource:file://x@1".
    std::string key() const;

    static ComponentRef of(const tools::Tool& tool);
    static ComponentRef of(const resources::Resource& resource);
    static ComponentRef of(const resources::ResourceTemplate& templ);
    static ComponentRef of(const prompts::Prompt& prompt);
};

/// Which components an enable/disable call applies to. Every criterion set
/// must match (an empty filter matches nothing); `match_all` matches every
/// component.
struct ComponentFilter
{
    /// Component names, or resource URIs / URI templates.
    std::optional<std::set<std::string>> names;
    /// Component keys. A key without `@` matches every version of that
    /// component.
    std::optional<std::set<std::string>> keys;
    /// Unversioned components never match a version spec.
    std::optional<util::versions::VersionSpec> version;
    /// A component matches when it has at least one of these tags.
    std::optional<std::set<std::string>> tags;
    std::optional<std::set<ComponentKind>> components;
    bool match_all{false};

    bool matches(const ComponentRef& component) const;
};

/// One enable or disable mark.
struct VisibilityRule : ComponentFilter
{
    bool enabled{false};

    Json to_json() const;
    static VisibilityRule from_json(const Json& value);
};

/// Whether @p rules leave @p component enabled: the last matching rule wins,
/// and a component no rule matches stays enabled.
bool rules_enable(const std::vector<VisibilityRule>& rules, const ComponentRef& component,
                  bool enabled = true);

/// Shows and hides components by stacked enable/disable rules. Later rules
/// override earlier ones.
class Visibility : public Transform
{
  public:
    /// Enable what @p filter matches. With @p only, everything else is
    /// disabled first.
    void enable(const ComponentFilter& filter, bool only = false);
    void disable(const ComponentFilter& filter);

    /// Disable the components with these keys. Empty = no-op.
    void disable(const std::vector<std::string>& keys = {});

    /// Enable component keys.
    /// @param only If true, ONLY these keys are enabled (allowlist mode)
    void enable(const std::vector<std::string>& keys = {}, bool only = false);

    /// Drop every rule (all components enabled).
    void reset();

    std::vector<VisibilityRule> rules() const;

    /// Whether a component with this key (`tool:name`, `tool:name@v1`) is
    /// enabled, judged on the key alone.
    bool is_enabled(const std::string& key) const;
    bool is_enabled(const ComponentRef& component) const;

    std::vector<tools::Tool> list_tools(const ListToolsNext& call_next) const override;
    std::optional<tools::Tool> get_tool(const std::string& name,
                                        const GetToolNext& call_next) const override;

    std::vector<resources::Resource>
    list_resources(const ListResourcesNext& call_next) const override;
    std::optional<resources::Resource>
    get_resource(const std::string& uri, const GetResourceNext& call_next) const override;

    std::vector<resources::ResourceTemplate>
    list_resource_templates(const ListResourceTemplatesNext& call_next) const override;
    std::optional<resources::ResourceTemplate>
    get_resource_template(const std::string& uri,
                          const GetResourceTemplateNext& call_next) const override;

    std::vector<prompts::Prompt> list_prompts(const ListPromptsNext& call_next) const override;
    std::optional<prompts::Prompt> get_prompt(const std::string& name,
                                              const GetPromptNext& call_next) const override;

  private:
    mutable std::mutex mutex_;
    std::vector<VisibilityRule> rules_;
};

} // namespace fastmcpp::providers::transforms
