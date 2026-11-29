#include "fastmcpp/apps/config.hpp"

#include "../internal/env.hpp"
#include "../internal/pyjson.hpp"
#include "../internal/pyurl.hpp"
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/util/crypto.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace fastmcpp::apps
{

namespace
{

constexpr const char* kHashedUriPrefix = "ui://prefab/tool/";
constexpr const char* kRendererSuffix = "/renderer.html";
constexpr const char* kCdnOrigin = "https://cdn.jsdelivr.net";

std::string hex(const std::array<std::uint8_t, 32>& digest)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (auto b : digest)
    {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0f]);
    }
    return out;
}

bool is_lower_hex(const std::string& text)
{
    return std::all_of(text.begin(), text.end(),
                       [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool starts_with(const std::string& text, const std::string& prefix)
{
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool ends_with(const std::string& text, const std::string& suffix)
{
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

const Json* object_member(const Json& object, const char* key)
{
    if (!object.is_object())
        return nullptr;
    auto it = object.find(key);
    if (it == object.end())
        return nullptr;
    return &*it;
}

const Json* ui_object(const Json& meta)
{
    const Json* ui = object_member(meta, "ui");
    return ui && ui->is_object() ? ui : nullptr;
}

// A CSP domain list under its snake or camel name; nullopt unless a list.
std::optional<std::vector<std::string>> domain_list(const Json& csp, const char* snake,
                                                    const char* camel)
{
    const Json* value = object_member(csp, snake);
    if (!value || value->is_null())
        value = object_member(csp, camel);
    if (!value || !value->is_array())
        return std::nullopt;
    std::vector<std::string> out;
    for (const auto& item : *value)
        if (item.is_string())
            out.push_back(item.get<std::string>());
    return out;
}

std::optional<std::vector<std::string>>
merge_domain_lists(const std::optional<std::vector<std::string>>& base,
                   const std::optional<std::vector<std::string>>& extra)
{
    if (!base && !extra)
        return std::nullopt;
    std::vector<std::string> combined = base ? *base : std::vector<std::string>{};
    if (extra)
        for (const auto& item : *extra)
            if (std::find(combined.begin(), combined.end(), item) == combined.end())
                combined.push_back(item);
    if (combined.empty())
        return std::nullopt;
    return combined;
}

std::optional<std::vector<std::string>> renderer_domains(const Json& csp, const char* key)
{
    const Json* value = object_member(csp, key);
    if (!value || !value->is_array())
        return std::nullopt;
    return value->get<std::vector<std::string>>();
}

struct CspField
{
    const char* snake;
    const char* camel;
};

constexpr CspField kCspFields[] = {
    {"connect_domains", "connectDomains"},
    {"resource_domains", "resourceDomains"},
    {"frame_domains", "frameDomains"},
    {"base_uri_domains", "baseUriDomains"},
};

// Permissions as the resource carries them: known fields under their wire
// names, unset ones dropped, extra fields kept.
Json normalize_permissions(const Json& raw)
{
    Json out = Json::object();
    for (const auto& [key, value] : raw.items())
    {
        if (value.is_null())
            continue;
        if (key == "clipboard_write")
        {
            if (!raw.contains("clipboardWrite"))
                out["clipboardWrite"] = value;
            continue;
        }
        out[key] = value;
    }
    return out;
}

std::string renderer_base_url(const std::string& mode)
{
    if (mode == "cdn")
        return std::string("https://cdn.jsdelivr.net/npm/@prefecthq/prefab-ui@") +
               PREFAB_RENDERER_VERSION + "/dist/app";
    return mode;
}

} // namespace

// ---------------------------------------------------------------------------
// Addressing
// ---------------------------------------------------------------------------

std::string hash_tool(const std::string& app_name, const std::string& tool_name)
{
    std::string payload = app_name;
    payload.push_back('\0');
    payload += tool_name;
    return hex(util::crypto::sha256(payload)).substr(0, HASH_LENGTH);
}

std::string hashed_backend_name(const std::string& app_name, const std::string& tool_name)
{
    return "__" + hash_tool(app_name, tool_name) + "_" + tool_name;
}

std::optional<std::pair<std::string, std::string>>
parse_hashed_backend_name(const std::string& name)
{
    if (!starts_with(name, "__"))
        return std::nullopt;
    const std::string rest = name.substr(2);
    if (rest.size() <= HASH_LENGTH + 1)
        return std::nullopt;
    std::string prefix = rest.substr(0, HASH_LENGTH);
    if (rest[HASH_LENGTH] != '_' || !is_lower_hex(prefix))
        return std::nullopt;
    return std::make_pair(std::move(prefix), rest.substr(HASH_LENGTH + 1));
}

std::string hashed_resource_uri(const std::string& app_name, const std::string& tool_name)
{
    return kHashedUriPrefix + hash_tool(app_name, tool_name) + kRendererSuffix;
}

std::optional<std::string> parse_hashed_resource_uri(const std::string& uri)
{
    const std::string prefix = kHashedUriPrefix;
    const std::string suffix = kRendererSuffix;
    if (!starts_with(uri, prefix) || !ends_with(uri, suffix) ||
        uri.size() < prefix.size() + suffix.size())
        return std::nullopt;
    std::string h = uri.substr(prefix.size(), uri.size() - prefix.size() - suffix.size());
    if (h.size() != HASH_LENGTH || !is_lower_hex(h))
        return std::nullopt;
    return h;
}

Json effective_meta(const tools::Tool& tool)
{
    Json meta = tool.meta() && tool.meta()->is_object() ? *tool.meta() : Json::object();
    if (tool.app() && !tool.app()->empty())
        meta["ui"] = *tool.app();
    return meta;
}

Json effective_meta(const client::ToolInfo& info)
{
    Json meta = info._meta && info._meta->is_object() ? *info._meta : Json::object();
    if (info.app && !info.app->empty())
        meta["ui"] = *info.app;
    return meta;
}

std::optional<std::string> tool_identity(const Json& meta)
{
    const Json* fastmcp_meta = object_member(meta, "fastmcp");
    if (!fastmcp_meta || !fastmcp_meta->is_object())
        return std::nullopt;
    const Json* identity = object_member(*fastmcp_meta, TOOL_HASH_META_KEY);
    if (!identity || !identity->is_string())
        return std::nullopt;
    return identity->get<std::string>();
}

bool is_app_tool_with_identity(const Json& meta, const std::string& tool_hash)
{
    if (tool_identity(meta) != tool_hash)
        return false;
    const Json* ui = ui_object(meta);
    if (!ui)
        return false;
    const Json* visibility = object_member(*ui, "visibility");
    if (!visibility)
        return false;
    if (visibility->is_array())
        return std::find(visibility->begin(), visibility->end(), Json("app")) != visibility->end();
    if (visibility->is_object())
        return visibility->contains("app");
    if (visibility->is_string())
        return visibility->get<std::string>().find("app") != std::string::npos;
    return false;
}

bool is_model_visible(const Json& meta)
{
    const Json* ui = ui_object(meta);
    if (!ui)
        return true;
    const Json* visibility = object_member(*ui, "visibility");
    if (!visibility || !visibility->is_array())
        return true;
    return std::find(visibility->begin(), visibility->end(), Json("model")) != visibility->end();
}

bool is_model_visible(const tools::Tool& tool)
{
    return is_model_visible(effective_meta(tool));
}

bool is_prefab_tool(const Json& meta)
{
    const Json* ui = ui_object(meta);
    if (!ui)
        return false;
    const Json* uri = object_member(*ui, "resourceUri");
    return uri && uri->is_string() && uri->get<std::string>() == PREFAB_RENDERER_URI;
}

bool is_prefab_tool(const tools::Tool& tool)
{
    return is_prefab_tool(effective_meta(tool));
}

const client::ToolInfo* find_listed_tool(const std::vector<client::ToolInfo>& tools,
                                         const std::string& name)
{
    for (const auto& tool : tools)
        if (tool.name == name)
            return &tool;
    auto parsed = parse_hashed_backend_name(name);
    if (!parsed)
        return nullptr;
    for (const auto& tool : tools)
        if (is_app_tool_with_identity(effective_meta(tool), parsed->first))
            return &tool;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Renderer
// ---------------------------------------------------------------------------

std::string renderer_mode()
{
    std::string url = internal::getenv_string("PREFAB_RENDERER_URL").value_or("");
    while (!url.empty() && url.back() == '/')
        url.pop_back();
    if (!url.empty())
        return url;
    if (!internal::getenv_string("PREFAB_BUNDLED_RENDERER").value_or("").empty())
        return "bundled";
    return "cdn";
}

Json renderer_csp(const std::string& mode)
{
    if (mode == "cdn")
        return Json{{"resource_domains", Json::array({kCdnOrigin})}};
    if (mode == "bundled")
        return Json{{"resource_domains", Json::array()}};
    auto parts = internal::pyurl::urlparse(mode);
    std::string origin = parts.scheme + "://";
    auto host = internal::pyurl::hostname(parts);
    origin += host ? *host : std::string("None");
    if (auto port = internal::pyurl::port(parts); port && *port != 0)
        origin += ":" + std::to_string(*port);
    return Json{{"resource_domains", Json::array({origin})}};
}

std::string renderer_html(const std::string& mode)
{
    if (mode == "bundled")
    {
        const std::string path = internal::getenv_string("PREFAB_BUNDLED_RENDERER").value_or("");
        std::ifstream in(path, std::ios::binary);
        if (path.empty() || !in)
            throw fastmcpp::Error(
                "The bundled Prefab renderer is not available: set PREFAB_BUNDLED_RENDERER to "
                "the path of the renderer page, or unset it to load the renderer from the CDN");
        std::ostringstream text;
        text << in.rdbuf();
        return text.str();
    }
    const std::string base = renderer_base_url(mode);
    return "<!doctype html>\n<html lang=\"en\">\n<head>\n  <meta charset=\"UTF-8\">\n"
           "  <meta name=\"viewport\" content=\"width=device-width, initial-scale=1.0\">\n"
           "  <title>Prefab</title>\n  <link rel=\"stylesheet\" crossorigin href=\"" +
           base +
           "/renderer.css\">\n</head>\n<body>\n  <div id=\"root\"></div>\n"
           "  <script type=\"module\" crossorigin src=\"" +
           base + "/renderer.js\"></script>\n</body>\n</html>\n";
}

AppConfig prefab_app_config(AppConfig config)
{
    if (!config.resource_uri)
        config.resource_uri = PREFAB_RENDERER_URI;
    const Json defaults = renderer_csp(renderer_mode());
    const Json user = config.csp && config.csp->is_object() ? *config.csp : Json::object();

    Json merged = Json::object();
    for (const auto& [key, value] : user.items())
    {
        bool known = false;
        for (const auto& field : kCspFields)
            known = known || key == field.snake || key == field.camel;
        if (!known && !value.is_null())
            merged[key] = value;
    }
    for (const auto& field : kCspFields)
    {
        auto user_list = domain_list(user, field.snake, field.camel);
        std::optional<std::vector<std::string>> value = user_list;
        if (std::string(field.snake) == "connect_domains" ||
            std::string(field.snake) == "resource_domains")
            value = merge_domain_lists(renderer_domains(defaults, field.snake), user_list);
        if (value)
            merged[field.camel] = *value;
    }
    config.csp = std::move(merged);
    return config;
}

RendererResource build_renderer_resource(const Json& meta)
{
    RendererResource out;
    out.mode = renderer_mode();
    const Json defaults = renderer_csp(out.mode);
    const Json* ui = ui_object(meta);
    const Json* raw_csp = ui ? object_member(*ui, "csp") : nullptr;
    const Json user_csp = raw_csp && raw_csp->is_object() ? *raw_csp : Json::object();

    Json csp = Json::object();
    for (const auto& field : kCspFields)
    {
        auto merged = merge_domain_lists(renderer_domains(defaults, field.snake),
                                         domain_list(user_csp, field.snake, field.camel));
        if (!merged)
            continue;
        std::set<std::string> unique(merged->begin(), merged->end());
        csp[field.camel] = std::vector<std::string>(unique.begin(), unique.end());
    }
    if (!csp.empty())
        out.app.csp = csp;

    if (ui)
    {
        const Json* perms = object_member(*ui, "permissions");
        if (perms && perms->is_object())
            out.app.permissions = normalize_permissions(*perms);
        const Json* domain = object_member(*ui, "domain");
        if (domain && domain->is_string())
            out.app.domain = domain->get<std::string>();
        const Json* border = object_member(*ui, "prefersBorder");
        if (border && border->is_boolean())
            out.app.prefers_border = border->get<bool>();
    }

    Json ui_meta = out.app;
    out.meta = Json{{"ui", ui_meta}};
    Json identity = {{"meta", out.meta},
                     {"mime_type", UI_MIME_TYPE},
                     {"mode", out.mode},
                     {"version", PREFAB_RENDERER_VERSION}};
    const std::string text =
        internal::pyjson::dumps_compact(internal::pyjson::OrderedJson::parse(identity.dump()));
    out.uri = "ui://prefab/renderer/" + hex(util::crypto::sha256(text)) + kRendererSuffix;
    return out;
}

resources::Resource renderer_resource(const RendererResource& renderer, const std::string& uri)
{
    resources::Resource resource;
    resource.uri = uri;
    resource.name = "Prefab Renderer";
    resource.mime_type = UI_MIME_TYPE;
    if (!renderer.app.empty())
        resource.app = renderer.app;
    const std::string mode = renderer.mode;
    resource.provider = [uri, mode](const Json&)
    {
        resources::ResourceContent content;
        content.uri = uri;
        content.mime_type = UI_MIME_TYPE;
        content.data = renderer_html(mode);
        return content;
    };
    return resource;
}

std::string prefab_tool_hash(const Json& meta, const std::string& name)
{
    const Json* fastmcp_meta = object_member(meta, "fastmcp");
    if (fastmcp_meta && fastmcp_meta->is_object())
    {
        const Json* h = object_member(*fastmcp_meta, TOOL_HASH_META_KEY);
        if (h && h->is_string() && h->get<std::string>().size() == HASH_LENGTH)
            return h->get<std::string>();
        const Json* app = object_member(*fastmcp_meta, "app");
        if (app && app->is_string())
            return hash_tool(app->get<std::string>(), name);
    }
    return hash_tool("", name);
}

void rewrite_tool_meta_for_wire(client::ToolInfo& info)
{
    const Json meta = effective_meta(info);
    if (!is_prefab_tool(meta))
        return;
    const RendererResource renderer = build_renderer_resource(meta);
    AppConfig app = info.app ? *info.app : AppConfig{};
    if (!info.app && meta.contains("ui"))
        app = meta["ui"].get<AppConfig>();
    app.resource_uri = renderer.uri;
    app.csp.reset();
    app.permissions.reset();
    app.domain.reset();
    app.prefers_border.reset();
    info.app = app;
    if (info._meta && info._meta->is_object())
        info._meta->erase("ui");
}

// ---------------------------------------------------------------------------
// Payload tool names
// ---------------------------------------------------------------------------

namespace
{

void walk_tool_calls(Json& node, std::vector<Json*>& found)
{
    if (node.is_object())
    {
        auto action = node.find("action");
        auto tool = node.find("tool");
        if (action != node.end() && *action == "toolCall" && tool != node.end() &&
            tool->is_string())
            found.push_back(&node);
        for (auto& [key, value] : node.items())
            walk_tool_calls(value, found);
    }
    else if (node.is_array())
    {
        for (auto& item : node)
            walk_tool_calls(item, found);
    }
}

using NameMap = std::vector<std::pair<std::string, std::string>>;

NameMap read_map(const Json& payload)
{
    NameMap out;
    const Json* meta = object_member(payload, "_meta");
    const Json* fastmcp_meta = meta ? object_member(*meta, "fastmcp") : nullptr;
    const Json* names = fastmcp_meta ? object_member(*fastmcp_meta, "toolNames") : nullptr;
    if (!names || !names->is_object())
        return out;
    for (const auto& [key, value] : names->items())
        if (value.is_string())
            out.emplace_back(key, value.get<std::string>());
    return out;
}

const std::string* lookup(const NameMap& map, const std::string& key)
{
    for (const auto& entry : map)
        if (entry.first == key)
            return &entry.second;
    return nullptr;
}

void write_map(Json& payload, const NameMap& names)
{
    if (!payload.contains("_meta"))
        payload["_meta"] = Json::object();
    Json& meta = payload["_meta"];
    if (!meta.is_object())
        return;
    if (!meta.contains("fastmcp"))
        meta["fastmcp"] = Json::object();
    Json& fastmcp_meta = meta["fastmcp"];
    if (!fastmcp_meta.is_object())
        return;
    Json out = Json::object();
    for (const auto& [key, value] : names)
        out[key] = value;
    fastmcp_meta["toolNames"] = std::move(out);
}

} // namespace

void annotate_payload_identities(Json& payload)
{
    if (!payload.is_object())
        return;
    NameMap addresses = read_map(payload);
    std::vector<Json*> actions;
    walk_tool_calls(payload, actions);
    for (Json* action : actions)
    {
        const std::string tool = (*action)["tool"].get<std::string>();
        if (lookup(addresses, tool))
            continue;
        if (parse_hashed_backend_name(tool))
            addresses.emplace_back(tool, tool);
    }
    if (!addresses.empty())
        write_map(payload, addresses);
}

bool payload_has_identities(const Json& payload)
{
    return payload.is_object() && !read_map(payload).empty();
}

void rewrite_payload_tool_names(
    Json& payload, const std::function<std::optional<std::string>(const std::string&)>& resolve)
{
    if (!payload.is_object())
        return;
    const NameMap addresses = read_map(payload);
    if (addresses.empty())
        return;
    NameMap rebound;
    for (const auto& [current, address] : addresses)
    {
        auto parsed = parse_hashed_backend_name(address);
        if (!parsed)
            parsed = parse_hashed_backend_name("__" + address);
        std::optional<std::string> name = parsed ? resolve(parsed->first) : std::nullopt;
        const std::string new_name = name ? *name : address;
        if (new_name != current)
            rebound.emplace_back(current, new_name);
    }
    if (rebound.empty())
        return;
    std::vector<Json*> actions;
    walk_tool_calls(payload, actions);
    for (Json* action : actions)
        if (const std::string* name = lookup(rebound, (*action)["tool"].get<std::string>()))
            (*action)["tool"] = *name;
    NameMap updated;
    for (const auto& [name, address] : addresses)
    {
        const std::string* renamed = lookup(rebound, name);
        updated.emplace_back(renamed ? *renamed : name, address);
    }
    write_map(payload, updated);
}

void rebind_payload_tool_names(Json& call_result, const std::vector<client::ToolInfo>& listing)
{
    if (!call_result.is_object() || !call_result.contains("structuredContent"))
        return;
    Json& payload = call_result["structuredContent"];
    if (!payload_has_identities(payload))
        return;

    std::map<std::string, std::vector<const client::ToolInfo*>> claimed_by;
    std::map<std::string, std::set<std::optional<std::string>>> owners_of;
    for (const auto& tool : listing)
    {
        auto identity = tool_identity(effective_meta(tool));
        owners_of[tool.name].insert(identity);
        if (identity)
            claimed_by[*identity].push_back(&tool);
    }

    auto resolve = [&](const std::string& identity) -> std::optional<std::string>
    {
        auto it = claimed_by.find(identity);
        if (it == claimed_by.end())
            return std::nullopt;
        std::set<std::string> names;
        std::set<std::string> keys;
        for (const auto* tool : it->second)
        {
            names.insert(tool->name);
            keys.insert(tool->name + "@" + tool->version.value_or(""));
        }
        if (names.size() != 1 || keys.size() != it->second.size())
            return std::nullopt;
        const std::string& name = *names.begin();
        const auto& owners = owners_of[name];
        if (owners.size() != 1 || *owners.begin() != std::optional<std::string>(identity))
            return std::nullopt;
        return name;
    };
    rewrite_payload_tool_names(payload, resolve);
}

} // namespace fastmcpp::apps
