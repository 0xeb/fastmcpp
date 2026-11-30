#include "fastmcpp/contrib/component_manager.hpp"

#include "fastmcpp/app.hpp"
#include "fastmcpp/server/auth.hpp"
#include "fastmcpp/util/json.hpp"

#include <algorithm>
#include <cctype>
#include <memory>

namespace fastmcpp::contrib
{

namespace
{
using providers::transforms::ComponentFilter;
using providers::transforms::ComponentKind;

std::string percent_decode(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i)
        if (in[i] == '%' && i + 2 < in.size() &&
            std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(in[i + 2])))
        {
            out.push_back(static_cast<char>(std::stoi(in.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        }
        else
            out.push_back(in[i]);
    return out;
}

std::string regex_escape(const std::string& text)
{
    std::string out;
    for (char c : text)
    {
        if (std::string("\\^$.|?*+()[]{}").find(c) != std::string::npos)
            out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

CustomRouteResponse json_response(int status, const Json& body)
{
    CustomRouteResponse res;
    res.status = status;
    res.body = body.dump();
    res.content_type = "application/json";
    return res;
}

/// The gate a request must pass: the server's provider with its required
/// scopes plus @p extra. nullptr when the routes are open.
std::shared_ptr<server::auth::RequireAuth>
make_gate(const FastMCP& server, const std::optional<std::vector<std::string>>& extra)
{
    const auto& provider = server.auth();
    if (!provider && !extra)
        return nullptr;
    std::vector<std::string> scopes =
        provider ? provider->required_scopes() : std::vector<std::string>{};
    for (const auto& scope : extra.value_or(std::vector<std::string>{}))
        if (std::find(scopes.begin(), scopes.end(), scope) == scopes.end())
            scopes.push_back(scope);
    std::optional<std::string> metadata_url;
    std::optional<std::vector<std::string>> challenge;
    if (provider)
    {
        challenge = provider->get_challenge_scopes(scopes);
        if (auto resource = provider->resource_url(provider->mcp_path()))
            metadata_url = server::auth::build_resource_metadata_url(*resource);
    }
    return std::make_shared<server::auth::RequireAuth>(provider, scopes, metadata_url, challenge);
}

CustomRouteResponse reject(const server::auth::AuthRejection& rejection)
{
    CustomRouteResponse res;
    res.status = rejection.status;
    res.body = rejection.body;
    res.content_type = rejection.body.empty() ? std::string() : rejection.content_type;
    for (const auto& [k, v] : rejection.headers)
        res.headers[k] = v;
    return res;
}
} // namespace

void set_up_component_manager(FastMCP& server, const std::string& path,
                              std::optional<std::vector<std::string>> required_scopes)
{
    std::string prefix = path == "/" ? std::string() : path;
    while (!prefix.empty() && prefix.back() == '/')
        prefix.pop_back();
    if (!prefix.empty() && prefix.front() != '/')
        prefix.insert(prefix.begin(), '/');

    FastMCP* target = &server;
    auto add = [&](const std::string& collection, const char* kind_name, const char* action)
    {
        const bool enable = std::string(action) == "enable";
        const std::string base = prefix + "/" + collection + "/";
        const std::string suffix = std::string("/") + action;
        // Tool and prompt names are one segment; a resource URI may span several.
        const std::string capture = collection == "resources" ? "(.+)" : "([^/]+)";
        CustomRoute route;
        route.method = "POST";
        route.path = regex_escape(base) + capture + regex_escape(suffix);
        const std::string kind = kind_name;
        route.handler = [target, required_scopes, base, suffix, kind, enable,
                         collection](const CustomRouteRequest& req)
        {
            // Resolved per request, so an auth provider set after setup applies.
            if (auto gate = make_gate(*target, required_scopes))
            {
                std::optional<std::string> authorization;
                for (const auto& [k, v] : req.headers)
                {
                    std::string lower = k;
                    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c)
                                   { return static_cast<char>(std::tolower(c)); });
                    if (lower == "authorization")
                        authorization = v;
                }
                auto result = gate->authenticate(authorization);
                if (!result.admitted())
                    return reject(*result.rejection);
            }
            const std::string& p = req.path;
            if (p.size() < base.size() + suffix.size())
                return json_response(404, Json{{"error", "Not Found"}});
            const std::string name =
                percent_decode(p.substr(base.size(), p.size() - base.size() - suffix.size()));

            ComponentFilter filter;
            filter.names = std::set<std::string>{name};
            if (collection == "resources")
                filter.components = std::set<ComponentKind>{name.find('{') != std::string::npos
                                                                ? ComponentKind::Template
                                                                : ComponentKind::Resource};
            else
                filter.components = std::set<ComponentKind>{
                    collection == "tools" ? ComponentKind::Tool : ComponentKind::Prompt};
            auto version = req.query_params.find("version");
            if (version != req.query_params.end() && !version->second.empty())
            {
                util::versions::VersionSpec spec;
                spec.eq = version->second;
                filter.version = spec;
            }
            if (enable)
                target->enable(filter);
            else
                target->disable(filter);
            return json_response(200,
                                 Json{{"message", std::string(enable ? "Enabled " : "Disabled ") +
                                                      kind + ": " + name}});
        };
        server.add_custom_route(std::move(route));
    };
    add("tools", "tool", "enable");
    add("tools", "tool", "disable");
    add("resources", "resource", "enable");
    add("resources", "resource", "disable");
    add("prompts", "prompt", "enable");
    add("prompts", "prompt", "disable");
}

} // namespace fastmcpp::contrib
