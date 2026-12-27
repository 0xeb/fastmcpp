#pragma once
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/resources/resource.hpp"
#include "fastmcpp/resources/template.hpp"
#include "fastmcpp/util/component_index.hpp"

#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

namespace fastmcpp::resources
{

class ResourceManager
{
    using Pin = util::versions::Pin;

  public:
    void register_resource(const Resource& res)
    {
        by_uri_.put(res.uri, res);
    }

    /// Server-wide path-safety default for templated reads (nullopt disables).
    void set_default_security(std::optional<ResourceSecurity> security)
    {
        default_security_ = std::move(security);
    }

    const std::optional<ResourceSecurity>& default_security() const
    {
        return default_security_;
    }

    void register_template(ResourceTemplate templ)
    {
        templ.parse();
        templates_.put(templ.uri_template, templ);
    }

    const Resource* exact(const std::string& uri, const Pin& version) const
    {
        return by_uri_.exact(uri, version);
    }
    const ResourceTemplate* exact_template(const std::string& uri, const Pin& version) const
    {
        return templates_.exact(uri, version);
    }
    const Resource* find(const std::string& uri, const Pin& pin,
                         const std::function<bool(const Resource&)>& allowed) const
    {
        return by_uri_.find(uri, pin, allowed);
    }
    const Resource& get(const std::string& uri, const Pin& pin = {}) const
    {
        if (auto res = by_uri_.find(uri, pin))
            return *res;
        throw NotFoundError("Resource not found: " + uri);
    }
    bool has(const std::string& uri, const Pin& pin = {}) const
    {
        return by_uri_.find(uri, pin) != nullptr;
    }
    void remove_resource(const std::string& uri, const Pin& version = {})
    {
        by_uri_.remove(uri, version);
    }
    void remove_template(const std::string& uri, const Pin& version = {})
    {
        templates_.remove(uri, version);
    }
    std::vector<Resource> list() const
    {
        return by_uri_.list();
    }
    std::vector<ResourceTemplate> list_templates() const
    {
        return templates_.list();
    }

    ResourceContent read(const std::string& uri, const Json& params = Json::object(),
                         const std::function<bool(const ResourceTemplate&)>& template_allowed = {},
                         Pin pin = {},
                         const std::function<bool(const Resource&)>& resource_allowed = {}) const
    {
        if (!pin)
            pin = util::versions::component_pin(params);
        if (auto res = by_uri_.find(uri, pin, resource_allowed))
        {
            if (res->provider)
            {
                ResourceContent content = res->provider(params);
                if (!content.mime_type)
                    content.mime_type = res->mime_type;
                return content;
            }
            return ResourceContent{uri, res->mime_type, std::string{}};
        }
        if (auto match = match_template(uri, pin, template_allowed))
        {
            auto& [templ, raw] = *match;
            templ->enforce_security(raw, uri, default_security_);
            Json merged_params = templ->build_typed_params(raw, uri);
            for (const auto& [key, value] : params.items())
                merged_params[key] = value;
            if (templ->provider)
                return templ->provider(merged_params);
            return ResourceContent{uri, templ->mime_type, std::string{}};
        }
        throw NotFoundError("Resource not found: " + uri);
    }

    using Match = std::pair<const ResourceTemplate*, std::unordered_map<std::string, std::string>>;
    std::optional<Match>
    match_template(const std::string& uri, const Pin& pin = {},
                   const std::function<bool(const ResourceTemplate&)>& allowed = {}) const
    {
        std::optional<Match> result;
        templates_.visit(
            [&](const ResourceTemplate& templ)
            {
                if (!util::versions::accepts(templ.version, pin) ||
                    (result && !util::versions::newer(templ.version, result->first->version)))
                    return;
                if (auto params = templ.match(uri); params && (!allowed || allowed(templ)))
                    result.emplace(&templ, std::move(*params));
            });
        return result;
    }

  private:
    util::versions::ComponentIndex<Resource> by_uri_;
    util::versions::ComponentIndex<ResourceTemplate> templates_;
    std::optional<ResourceSecurity> default_security_{ResourceSecurity{}};
};

} // namespace fastmcpp::resources
