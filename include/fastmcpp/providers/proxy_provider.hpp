#pragma once

/// @file proxy_provider.hpp
/// @brief A provider serving another MCP server's tools, resources, templates
///        and prompts through a client, so a proxy composes with local
///        components, other providers, transforms and mounts.

#include "fastmcpp/client/client.hpp"
#include "fastmcpp/providers/provider.hpp"
#include "fastmcpp/proxy.hpp"
#include "fastmcpp/skills/provider.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fastmcpp::providers
{

/// Serve a backend's components through @p client_factory, a fresh connected
/// client per operation.
///
/// Listings are cached for `cache_ttl` (300 s by default; 0 disables caching)
/// to resolve lookups by name; listing itself always asks the backend. A
/// backend that answers a listing with "method not found" has none of that
/// kind. With `skills`, the backend's Skills discovery (`skills/list`,
/// `skills/get`) is forwarded too: the provider registers the Skills
/// extension, and an entry is offered only when every file in its manifest is
/// served from this backend to the caller.
class ProxyProvider : public Provider, public skills::SkillSource
{
  public:
    using ClientFactory = ProxyApp::ClientFactory;

    struct Options
    {
        std::chrono::milliseconds cache_ttl{std::chrono::seconds(300)};
        /// Forward Skills discovery.
        bool skills = false;
        /// A backend that cannot be reached: Warn logs it and lists nothing
        /// from this provider (other components keep serving); Raise fails
        /// the listing.
        ProxyErrorStrategy error_strategy = ProxyErrorStrategy::Warn;
    };

    explicit ProxyProvider(ClientFactory client_factory);
    ProxyProvider(ClientFactory client_factory, Options options);

    const ClientFactory& client_factory() const
    {
        return client_factory_;
    }
    bool forwards_skills() const
    {
        return options_.skills;
    }

    /// A connected client for one operation.
    client::Client connect() const;

    std::vector<std::shared_ptr<server::ServerExtension>> required_extensions() const override;

    std::vector<tools::Tool> list_tools() const override;
    std::vector<tools::Tool> list_tools_for_pin(const util::versions::Pin& pin) const override;
    std::optional<tools::Tool> get_tool(const std::string& name) const override;
    std::vector<resources::Resource> list_resources() const override;
    std::vector<resources::Resource>
    list_resources_for_pin(const util::versions::Pin& pin) const override;
    std::optional<resources::Resource> get_resource(const std::string& uri) const override;
    std::vector<resources::ResourceTemplate> list_resource_templates() const override;
    std::vector<resources::ResourceTemplate>
    list_resource_templates_for_pin(const util::versions::Pin& pin) const override;
    std::optional<resources::ResourceTemplate>
    get_resource_template(const std::string& uri) const override;
    std::vector<prompts::Prompt> list_prompts() const override;
    std::vector<prompts::Prompt>
    list_prompts_for_pin(const util::versions::Pin& pin) const override;
    std::optional<prompts::Prompt> get_prompt(const std::string& name) const override;

    // Skills source (only consulted when `skills` is set and no transform is added).
    std::vector<skills::MCPSkill> list_skill_entries(const FastMCP& server) const override;
    std::optional<skills::MCPSkill> get_skill_entry(const FastMCP& server,
                                                    const std::string& uri) const override;
    std::vector<std::string> skill_uris(const std::optional<std::string>& uri) const override;
    /// Only with `skills`, and only untransformed: a transform could rename
    /// what the backend's manifests point at.
    bool offers_skills() const override;

    /// Whether @p uri is read through this provider from @p server.
    bool serves_resource(const FastMCP& server, const std::string& uri) const;

  private:
    template <typename T>
    struct Cache
    {
        std::vector<T> items;
        std::chrono::steady_clock::time_point at;
        bool valid = false;
    };

    bool fresh(std::chrono::steady_clock::time_point at) const;
    std::vector<tools::Tool> cached_tools() const;
    std::vector<resources::Resource> cached_resources() const;
    std::vector<resources::ResourceTemplate> cached_templates() const;
    std::vector<prompts::Prompt> cached_prompts() const;

    tools::Tool make_tool(const client::ToolInfo& info) const;
    resources::Resource make_resource(const client::ResourceInfo& info) const;
    resources::ResourceTemplate make_template(const client::ResourceTemplate& info) const;
    prompts::Prompt make_prompt(const client::PromptInfo& info) const;

    std::vector<skills::MCPSkill> backend_skills() const;
    std::optional<skills::MCPSkill> backend_skill(const std::string& uri) const;
    bool is_served(const FastMCP& server, const skills::MCPSkill& entry) const;

    ClientFactory client_factory_;
    Options options_;
    mutable std::mutex mutex_;
    mutable Cache<tools::Tool> tools_;
    mutable Cache<resources::Resource> resources_;
    mutable Cache<resources::ResourceTemplate> templates_;
    mutable Cache<prompts::Prompt> prompts_;
};

} // namespace fastmcpp::providers
