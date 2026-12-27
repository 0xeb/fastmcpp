#include "fastmcpp/providers/openapi_provider.hpp"

#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/server/auth_context.hpp"
#include "fastmcpp/server/request_scope.hpp"
#include "fastmcpp/util/crypto.hpp"
#include "fastmcpp/util/linear_regex.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <httplib.h>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace fastmcpp::providers
{

namespace
{
struct ParsedBaseUrl
{
    std::string scheme;
    std::string host;
    int port{80};
    std::string base_path;
};

ParsedBaseUrl parse_base_url(const std::string& url)
{
    std::regex pattern(R"(^(https?)://([^/:]+)(?::(\d+))?(/.*)?$)");
    std::smatch match;
    if (!std::regex_match(url, match, pattern))
        throw ValidationError("OpenAPIProvider requires base_url like http://host[:port][/path]");

    const std::string scheme = match[1].str();
    if (scheme != "http" && scheme != "https")
        throw ValidationError("OpenAPIProvider currently supports http:// and https:// base URLs");

    ParsedBaseUrl parsed;
    parsed.scheme = scheme;
    parsed.host = match[2].str();
    parsed.port = match[3].matched ? std::stoi(match[3].str()) : (scheme == "https" ? 443 : 80);
    parsed.base_path = match[4].matched ? match[4].str() : std::string();
    if (!parsed.base_path.empty() && parsed.base_path.back() == '/')
        parsed.base_path.pop_back();
    return parsed;
}

std::string url_encode_component(const std::string& value)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value)
    {
        const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                                c == '~';
        if (unreserved)
        {
            out.push_back(static_cast<char>(c));
            continue;
        }
        out.push_back('%');
        out.push_back(kHex[(c >> 4) & 0x0F]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

constexpr int kMaxPathDecodings = 32;

int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

// Decode valid %XX escapes once; an invalid '%' is kept as is (urllib.parse.unquote).
std::string percent_decode_once(const std::string& value)
{
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i)
    {
        if (value[i] == '%' && i + 2 < value.size())
        {
            const int hi = hex_value(value[i + 1]);
            const int lo = hex_value(value[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(value[i]);
    }
    return out;
}

bool has_dot_segment(const std::string& value)
{
    std::string normalized = value;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    size_t start = 0;
    while (true)
    {
        const size_t end = normalized.find('/', start);
        const std::string part =
            normalized.substr(start, end == std::string::npos ? end : end - start);
        if (part == "." || part == "..")
            return true;
        if (end == std::string::npos)
            return false;
        start = end + 1;
    }
}

// Path values stay data inside the declared route: '.'/'..' segments are rejected, raw or
// percent-encoded up to kMaxPathDecodings layers, before any request is sent.
void validate_path_value(const std::string& name, const std::string& raw, bool slashes)
{
    std::string decoded = raw;
    for (int round = 0; round < kMaxPathDecodings; ++round)
    {
        if (has_dot_segment(decoded))
            throw ValidationError("Path parameter '" + name + "' cannot contain dot segments");
        if (!slashes && decoded.find_first_of("/\\") != std::string::npos)
            throw ValidationError("Path parameter '" + name + "' cannot contain slashes");
        std::string expanded = percent_decode_once(decoded);
        if (expanded == decoded)
            return;
        decoded = std::move(expanded);
    }
    throw ValidationError("Path parameter '" + name + "' has too many encoding layers");
}

// quote(value, safe="").replace(".", "%2E")
std::string url_encode_path_value(const std::string& value)
{
    const std::string encoded = url_encode_component(value);
    std::string out;
    out.reserve(encoded.size());
    for (char c : encoded)
        if (c == '.')
            out += "%2E";
        else
            out.push_back(c);
    return out;
}

std::string to_string_value(const Json& value);

// OpenAPI "simple" style for a path parameter: each item is encoded on its own so the
// ',' / '=' separators stay literal; nested lists flatten one level.
std::string simple_path_segment(const std::string& name, const Json& value, bool explode,
                                bool slashes)
{
    auto encode = [&](const std::string& raw)
    {
        validate_path_value(name, raw, slashes);
        return url_encode_path_value(raw);
    };
    std::string out;
    auto append = [&](const std::string& part)
    {
        if (!out.empty())
            out += ",";
        out += part;
    };
    if (value.is_object())
    {
        for (auto it = value.cbegin(); it != value.cend(); ++it)
        {
            const auto k = encode(it.key());
            const auto v = encode(to_string_value(it.value()));
            append(explode ? k + "=" + v : k + "," + v);
        }
        return out;
    }
    if (value.is_array())
    {
        for (const auto& item : value)
        {
            if (item.is_array())
                for (const auto& inner : item)
                    append(encode(to_string_value(inner)));
            else
                append(encode(to_string_value(item)));
        }
        return out;
    }
    return encode(to_string_value(value));
}

// Turn a "simple" segment into the OpenAPI "label" or "matrix" form. Every item is
// already percent-encoded, so each literal ',' is a delimiter.
std::string restyle_path_segment(const std::string& name, const Json& value, std::string segment,
                                 const std::string& style, bool explode)
{
    auto replace_commas = [](std::string text, const std::string& with)
    {
        std::string out;
        for (char c : text)
            if (c == ',')
                out += with;
            else
                out += c;
        return out;
    };
    if (style == "label")
    {
        segment = "." + (explode ? replace_commas(segment, ".") : segment);
        if (segment.find_first_not_of('.') == std::string::npos)
            throw ValidationError("Path parameter '" + name +
                                  "' cannot serialize to a dot segment");
        return segment;
    }
    // An exploded matrix object names each property instead of the parameter.
    if (explode && value.is_object())
        return ";" + replace_commas(segment, ";");
    const std::string prefix = ";" + url_encode_component(name) + "=";
    if (explode && value.is_array())
        return prefix + replace_commas(segment, prefix);
    return prefix + segment;
}

// Explicit defaults serialize like an omitted encoding; anything else is an override.
bool uses_default_multipart_encoding(const Json& encoding)
{
    if (!encoding.is_object())
        return true;
    for (auto it = encoding.cbegin(); it != encoding.cend(); ++it)
    {
        const auto& k = it.key();
        const auto& v = it.value();
        const bool is_default = (k == "style" && v == "form") || (k == "explode" && v == true) ||
                                (k == "contentType" && v == "text/plain") ||
                                (k == "allowReserved" && v == false) ||
                                (k == "headers" && v.is_object() && v.empty());
        if (!is_default)
            return false;
    }
    return true;
}

std::string to_string_value(const Json& value)
{
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_boolean())
        return value.get<bool>() ? "true" : "false";
    return value.dump();
}

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string media_type(const std::string& value)
{
    auto bare = lower(value.substr(0, value.find(';')));
    bare.erase(0, bare.find_first_not_of(" \t"));
    bare.erase(bare.find_last_not_of(" \t") + 1);
    return bare;
}

bool ends_with(const std::string& value, const std::string& suffix)
{
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool json_media(const std::string& mime)
{
    return mime == "application/json" || mime == "text/json" || ends_with(mime, "+json");
}

bool text_media(const std::string& mime)
{
    return mime.rfind("text/", 0) == 0 || mime == "application/xml" || mime == "application/yaml" ||
           mime == "application/x-yaml" || mime == "application/javascript" ||
           mime == "application/x-ndjson" || ends_with(mime, "+xml") || ends_with(mime, "+yaml");
}

std::string trim(const std::string& value)
{
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string::npos)
        return {};
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

std::optional<std::string> decode_text(const std::string& bytes, const std::string& content_type)
{
    if (bytes.empty())
        return std::string{};
    std::istringstream parts(content_type);
    std::string part, charset = "utf8";
    while (std::getline(parts, part, ';'))
    {
        auto pos = part.find('=');
        if (pos == std::string::npos || lower(trim(part.substr(0, pos))) != "charset")
            continue;
        charset = lower(trim(part.substr(pos + 1)));
        charset.erase(std::remove_if(charset.begin(), charset.end(), [](char c)
                                     { return c == '-' || c == '_' || c == '"' || c == '\''; }),
                      charset.end());
        break;
    }
    if (charset == "ascii" || charset == "usascii")
    {
        if (std::any_of(bytes.begin(), bytes.end(), [](unsigned char c) { return c > 127; }))
            return std::nullopt;
        return bytes;
    }
    if (charset == "utf8" || charset == "utf8sig" || charset.empty())
    {
        try
        {
            (void)Json(bytes).dump();
        }
        catch (const Json::type_error&)
        {
            return std::nullopt;
        }
        if (charset == "utf8sig" && bytes.rfind("\xef\xbb\xbf", 0) == 0)
            return bytes.substr(3);
        return bytes;
    }
    std::string out;
    auto emit = [&](unsigned cp)
    {
        if (cp < 128)
        {
            out += static_cast<char>(cp);
            return;
        }
        if (cp < 2048)
            out += static_cast<char>(0xc0 | (cp >> 6));
        else
        {
            if (cp < 65536)
                out += static_cast<char>(0xe0 | (cp >> 12));
            else
            {
                out += static_cast<char>(0xf0 | (cp >> 18));
                out += static_cast<char>(0x80 | ((cp >> 12) & 63));
            }
            out += static_cast<char>(0x80 | ((cp >> 6) & 63));
        }
        out += static_cast<char>(0x80 | (cp & 63));
    };
    if (charset == "utf16" || charset == "utf16le" || charset == "utf16be")
    {
        if (bytes.size() % 2)
            return std::nullopt;
        const bool big =
            charset == "utf16be" || (charset == "utf16" && bytes.rfind("\xfe\xff", 0) == 0);
        auto unit = [&](size_t i) -> unsigned
        {
            return (static_cast<unsigned char>(bytes[i + !big]) << 8) |
                   static_cast<unsigned char>(bytes[i + big]);
        };
        size_t offset = charset == "utf16" && unit(0) == 0xfeff ? 2 : 0;
        for (size_t i = offset; i < bytes.size(); i += 2)
        {
            unsigned cp = unit(i);
            if (cp >= 0xd800 && cp < 0xdc00)
            {
                i += 2;
                if (i >= bytes.size() || unit(i) < 0xdc00 || unit(i) > 0xdfff)
                    return std::nullopt;
                cp = 65536 + ((cp - 0xd800) << 10) + (unit(i) - 0xdc00);
            }
            else if (cp >= 0xdc00 && cp <= 0xdfff)
                return std::nullopt;
            emit(cp);
        }
        return out;
    }
    bool windows = charset == "windows1252" || charset == "cp1252";
    if (!windows && charset != "iso88591" && charset != "latin1" && charset != "latin" &&
        charset != "l1")
        return std::nullopt;
    static constexpr unsigned cp1252[] = {
        0x20ac, 0,      0x201a, 0x192,  0x201e, 0x2026, 0x2020, 0x2021, 0x2c6,  0x2030, 0x160,
        0x2039, 0x152,  0,      0x17d,  0,      0,      0x2018, 0x2019, 0x201c, 0x201d, 0x2022,
        0x2013, 0x2014, 0x2dc,  0x2122, 0x161,  0x203a, 0x153,  0,      0x17e,  0x178};
    for (unsigned char c : bytes)
    {
        if (windows && c >= 128 && c < 160)
        {
            if (!cp1252[c - 128])
                return std::nullopt;
            emit(cp1252[c - 128]);
        }
        else
            emit(c);
    }
    return out;
}

std::string cookie_encode(const std::string& value, bool allow_equals)
{
    std::string out;
    for (unsigned char c : value)
        if ((c == '=' && allow_equals) ||
            std::string_view("!#$&'()*+-./:<>?@[]^_\x60{|}~").find(c) != std::string_view::npos)
            out += static_cast<char>(c);
        else
            out += url_encode_component(std::string(1, static_cast<char>(c)));
    return out;
}

Json response_value(const httplib::Response& res, const Json& schema, std::string uri)
{
    const auto mime = media_type(res.get_header_value("Content-Type"));
    const bool wrap = schema.value("x-fastmcp-wrap-result", false);
    auto value = Json::parse(res.body, nullptr, false);
    if (!value.is_discarded() &&
        (value.is_structured() || !schema.empty() || !text_media(mime) || json_media(mime)))
    {
        if (wrap || !value.is_object())
        {
            Json structured = {{"result", value}};
            if (!schema.empty())
                return structured;
            return Json{
                {"content", Json::array({Json{{"type", "text"}, {"text", structured.dump()}}})},
                {"structuredContent", structured},
                {"_meta", {{"fastmcp", {{"wrap_result", true}}}}}};
        }
        if (value.contains("content"))
            return Json{{"content", Json::array({Json{{"type", "text"}, {"text", value.dump()}}})},
                        {"structuredContent", value}};
        return value;
    }
    std::optional<std::string> decoded;
    if (res.body.empty() || text_media(mime))
        decoded = decode_text(res.body, res.get_header_value("Content-Type"));
    else if ((mime.empty() || mime == "application/octet-stream") &&
             res.body.find('\0') == std::string::npos)
        decoded = decode_text(res.body, "");
    Json block;
    std::string data;
    if (decoded)
    {
        data = std::move(*decoded);
        block = {{"type", "text"}, {"text", data}};
    }
    else
    {
        data = util::crypto::base64_encode(reinterpret_cast<const std::uint8_t*>(res.body.data()),
                                           res.body.size());
        if (mime.rfind("image/", 0) == 0 || mime.rfind("audio/", 0) == 0)
            block = {{"type", mime.substr(0, mime.find('/'))}, {"mimeType", mime}, {"data", data}};
        else
        {
            uri = uri.substr(0, uri.find_first_of("?#"));
            const auto start = uri.find("://") + 3;
            const auto at = uri.find('@', start);
            if (at < uri.find('/', start))
                uri.erase(start, at - start + 1);
            block = {{"type", "resource"},
                     {"resource",
                      {{"uri", uri},
                       {"mimeType", mime.empty() ? "application/octet-stream" : mime},
                       {"blob", data}}}};
        }
    }
    Json result = {{"content", Json::array({block})}};
    if (wrap)
        result["structuredContent"] = {{"result", data}};
    return result;
}

const Json& resolve(const Json& schema, const Json& root)
{
    const Json* current = &schema;
    std::unordered_set<const Json*> visited;
    while (current->contains("$ref") && current->at("$ref").is_string())
    {
        const auto ref = current->at("$ref").get<std::string>();
        if (ref.rfind("#/", 0) != 0 || !visited.insert(current).second)
            break;
        try
        {
            current = &root.at(Json::json_pointer(ref.substr(1)));
        }
        catch (const Json::exception&)
        {
            break;
        }
    }
    return *current;
}

// Traverse only schema keywords. Names in properties maps, defaults and
// examples are application data, including any "$ref" strings they contain.
template <class F>
void visit_schemas(Json& root, F fn)
{
    std::vector<Json*> pending{&root};
    while (!pending.empty())
    {
        Json& node = *pending.back();
        pending.pop_back();
        if (!node.is_object())
            continue;
        fn(node);
        for (const char* key :
             {"properties", "patternProperties", "$defs", "$definitions", "definitions",
              "dependentSchemas", "allOf", "oneOf", "anyOf", "prefixItems"})
            if (node.contains(key) && node[key].is_structured())
                for (auto& member : node[key])
                    pending.push_back(&member);
        for (const char* key :
             {"items", "additionalProperties", "contains", "contentSchema", "propertyNames",
              "unevaluatedItems", "unevaluatedProperties", "if", "then", "else", "not"})
            if (node.contains(key))
                pending.push_back(&node[key]);
    }
}

void convert_schema(Json& schema, const Json& spec, bool output)
{
    const bool legacy = spec.value("openapi", "3.0").rfind("3.0", 0) == 0;
    visit_schemas(
        schema,
        [&](Json& node)
        {
            if (node.contains("$ref") && node["$ref"].is_string())
            {
                auto& ref = node["$ref"].get_ref<std::string&>();
                if (ref.rfind("#/components/schemas/", 0) == 0)
                    ref = "#/$defs/" + ref.substr(21);
            }
            if (legacy && node.value("nullable", false))
            {
                if (node.contains("type"))
                {
                    auto& t = node["type"];
                    if (t.is_string())
                        t = Json::array({t, "null"});
                    else if (t.is_array() && std::find(t.begin(), t.end(), Json("null")) == t.end())
                        t.push_back("null");
                }
                else if (node.contains("allOf"))
                {
                    node["anyOf"] =
                        Json::array({Json{{"allOf", node["allOf"]}}, Json{{"type", "null"}}});
                    node.erase("allOf");
                }
                else if (node.contains("oneOf") || node.contains("anyOf"))
                {
                    if (node.contains("oneOf"))
                    {
                        node["anyOf"] = node["oneOf"];
                        node.erase("oneOf");
                    }
                    if (node["anyOf"].is_array())
                        node["anyOf"].push_back(Json{{"type", "null"}});
                }
            }
            if (legacy)
                for (const auto& pair : {std::pair{"exclusiveMinimum", "minimum"},
                                         std::pair{"exclusiveMaximum", "maximum"}})
                    if (node.contains(pair.first) && node[pair.first].is_boolean())
                    {
                        if (node[pair.first] == true && node.contains(pair.second))
                        {
                            node[pair.first] = node[pair.second];
                            node.erase(pair.second);
                        }
                        else
                            node.erase(pair.first);
                    }
            if (node.contains("properties") && node["properties"].is_object())
            {
                auto& props = node["properties"];
                for (auto it = props.begin(); it != props.end();)
                {
                    const auto& prop = resolve(*it, spec);
                    const auto* access = output ? "writeOnly" : "readOnly";
                    if ((prop.is_object() && prop.value(access, false)) ||
                        (it->is_object() && it->value(access, false)))
                    {
                        if (node.contains("required") && node["required"].is_array())
                        {
                            auto& req = node["required"];
                            req.erase(std::remove(req.begin(), req.end(), Json(it.key())),
                                      req.end());
                        }
                        it = props.erase(it);
                    }
                    else
                        ++it;
                }
            }
            for (const auto* key : {"nullable", "readOnly", "writeOnly", "discriminator",
                                    "deprecated", "externalDocs", "xml"})
                node.erase(key);
        });
}

Json definitions(const Json& spec, bool output)
{
    if (!spec.contains("components") || !spec["components"].contains("schemas") ||
        !spec["components"]["schemas"].is_object())
        return Json::object();
    const auto& source = spec["components"]["schemas"];
    Json defs = source;
    for (auto& [name, schema] : defs.items())
    {
        if (!output && schema.contains("discriminator") && schema["discriminator"].is_object())
        {
            const auto& disc = schema["discriminator"];
            auto tag = disc.value("propertyName", "");
            std::map<std::string, std::string> mappings;
            std::unordered_set<std::string> mapped;
            if (disc.contains("mapping") && disc["mapping"].is_object())
                for (const auto& [label, target] : disc["mapping"].items())
                    if (target.is_string())
                    {
                        auto ref = target.get<std::string>();
                        mappings[label] = ref.substr(ref.rfind('/') + 1);
                        mapped.insert(mappings[label]);
                    }
            for (const auto& [child, item] : source.items())
                if (item.contains("allOf") && !mapped.count(child) && child != name)
                    for (const auto& member : item["allOf"])
                        if (member.is_object() &&
                            member.value("$ref", "") == "#/components/schemas/" + name)
                            mappings.emplace(child, child);
            Json alternatives = Json::object();
            std::string labels;
            for (const auto& [label, child] : mappings)
            {
                if (!source.contains(child))
                    continue;
                if (!labels.empty())
                    labels += ", ";
                labels += "'" + label + "'";
                std::vector<const Json*> pending{&source[child]};
                std::unordered_set<const Json*> visited{&source[name]};
                while (!pending.empty())
                {
                    const auto& item = resolve(*pending.back(), spec);
                    pending.pop_back();
                    if (!visited.insert(&item).second)
                        continue;
                    if (item.contains("allOf"))
                        for (const auto& member : item["allOf"])
                            pending.push_back(&member);
                    if (item.contains("properties"))
                        for (const auto& [field, prop] : item["properties"].items())
                            if (!schema["properties"].contains(field))
                            {
                                auto& choices = alternatives[field];
                                if (std::find(choices.begin(), choices.end(), prop) ==
                                    choices.end())
                                    choices.push_back(prop);
                            }
                }
            }
            if (!tag.empty() && !labels.empty())
            {
                auto& property = schema["properties"][tag];
                if (!property.is_object())
                    property = {{"type", "string"}};
                property["description"] = property.value("description", "") +
                                          "Selects the variant. Accepted values: " + labels + ".";
                for (const auto& [field, choices] : alternatives.items())
                    schema["properties"][field] =
                        choices.size() == 1 ? choices[0] : Json{{"anyOf", choices}};
            }
        }
        convert_schema(schema, spec, output);
    }
    return defs;
}

Json wrap_schema(const Json& value)
{
    return Json{{"type", "object"},
                {"properties", {{"result", value}}},
                {"required", Json::array({"result"})}};
}

Json success_schema(const Json& responses, const Json& spec, const Json& components)
{
    std::vector<Json> schemas;
    for (const auto& [code, raw] : responses.items())
    {
        if (code.empty() || code.front() != '2')
            continue;
        const auto& response = resolve(raw, spec);
        if (!response.contains("content") || !response["content"].is_object() ||
            response["content"].empty())
            return Json::object();
        Json schema;
        for (const auto& [type, item] : response["content"].items())
        {
            const auto mime = media_type(type);
            if (!json_media(mime))
                return Json::object();
            if (!item.contains("schema"))
                continue;
            const auto& candidate = resolve(item["schema"], spec);
            if (candidate.is_object() && candidate.contains("type") &&
                candidate["type"] == "string" && candidate.value("format", "") == "binary")
                return Json::object();
            if (schema.is_null() || mime == "application/json")
                schema = candidate;
        }
        if (!schema.is_object() || schema.empty())
            return Json::object();
        convert_schema(schema, spec, true);
        if (std::find(schemas.begin(), schemas.end(), schema) == schemas.end())
            schemas.push_back(std::move(schema));
    }
    if (schemas.empty())
        return Json::object();
    const bool wrap = !schemas.front().contains("type") || schemas.front()["type"] != "object";
    Json defs = components;
    bool conflicts = false;
    for (auto& schema : schemas)
        if (schema.contains("$defs") && schema["$defs"].is_object() && !schema.contains("$id"))
            for (const auto& [name, def] : schema["$defs"].items())
            {
                if (defs.contains(name) && defs[name] != def && schemas.size() > 1)
                    conflicts = true;
                defs[name] = def;
            }
    if (conflicts)
        defs = Json::object();
    Json branches = Json::array();
    size_t index = 0;
    for (auto& schema : schemas)
    {
        const auto type = schema.value("type", Json());
        const bool split = !wrap && (type.is_null() ||
                                     (type.is_array() && std::find(type.begin(), type.end(),
                                                                   Json("object")) != type.end()));
        bool local = false;
        std::string name = "Response" + std::to_string(index++);
        while (defs.contains(name))
            name = "_" + name;
        auto prefix = "#/$defs/" + name;
        if (!schema.contains("$id"))
        {
            if (conflicts)
            {
                Json local_defs = components;
                if (schema.contains("$defs") && schema["$defs"].is_object())
                    local_defs.update(schema["$defs"]);
                schema["$defs"] = std::move(local_defs);
            }
            else
                schema.erase("$defs");
            if (schemas.size() > 1 || wrap)
                visit_schemas(schema,
                              [&](Json& node)
                              {
                                  if (!node.contains("$ref") || !node["$ref"].is_string())
                                      return;
                                  auto& ref = node["$ref"].get_ref<std::string&>();
                                  if (ref.rfind("#/", 0) == 0 &&
                                      (conflicts || ref.rfind("#/$defs/", 0) != 0))
                                  {
                                      ref = prefix + ref.substr(1);
                                      local = true;
                                  }
                              });
        }
        if (local || split)
        {
            defs[name] = schema;
            schema = {{"$ref", prefix}};
        }
        if (split)
        {
            branches.push_back(schema);
            auto wrapped = wrap_schema(schema);
            wrapped["not"]["properties"]["result"]["type"] = "object";
            branches.push_back(std::move(wrapped));
        }
        else if (!wrap && type != "object")
            branches.push_back(wrap_schema(schema));
        else
            branches.push_back(schema);
    }
    Json result = branches.size() == 1 ? branches[0] : Json{{"anyOf", branches}};
    if (wrap)
    {
        result = wrap_schema(result);
        result["x-fastmcp-wrap-result"] = true;
    }
    else
        result["type"] = "object";
    if (!defs.empty())
        result["$defs"] = std::move(defs);
    return result;
}

enum class Check
{
    Object,
    Null,
    Named,
    Extra
};

bool check_schema(const Json& root, const Json& schema, Check check, const std::string& key = "")
{
    std::map<const Json*, bool> memo;
    std::function<bool(const Json&, int)> test = [&](const Json& raw, int depth) -> bool
    {
        const auto& node = resolve(raw, root);
        if (depth > 64 || node.contains("$ref"))
            return false;
        if (!node.is_object())
            return check != Check::Named && node == true;
        auto [entry, fresh] = memo.emplace(&node, false);
        if (!fresh)
            return entry->second;
        if (check == Check::Null)
        {
            if (node.contains("type"))
            {
                const auto& type = node["type"];
                if (type != "null" && !(type.is_array() && std::find(type.begin(), type.end(),
                                                                     Json("null")) != type.end()))
                    return false;
            }
            if (node.contains("const") && !node["const"].is_null())
                return false;
            if (node.contains("enum") && std::find(node["enum"].begin(), node["enum"].end(),
                                                   Json(nullptr)) == node["enum"].end())
                return false;
            if (node.contains("not") && test(node["not"], depth + 1))
                return false;
        }
        if (check == Check::Object && node.contains("type"))
        {
            const auto& type = node["type"];
            return entry->second = type == "object" ||
                                   (type.is_array() && std::find(type.begin(), type.end(),
                                                                 Json("object")) != type.end());
        }
        if (check == Check::Named && node.contains("properties") &&
            node["properties"].contains(key))
            return entry->second = true;
        if (check == Check::Extra && node.contains("additionalProperties") &&
            node["additionalProperties"] == false)
        {
            bool matched = false;
            if (node.contains("patternProperties"))
                for (const auto& [pattern, unused] : node["patternProperties"].items())
                {
                    try
                    {
                        matched |= util::LinearRegex::compile(pattern).search(key);
                    }
                    catch (const util::LinearRegex::Error&)
                    {
                        matched = true;
                    }
                }
            if (!matched)
                return false;
        }
        for (const auto* k : {"anyOf", "oneOf", "allOf"})
        {
            if (!node.contains(k) || !node[k].is_array() || node[k].empty())
                continue;
            const auto& list = node[k];
            auto member = [&](const Json& child) { return test(child, depth + 1); };
            if (check == Check::Null && std::string(k) == "oneOf")
            {
                if (std::count_if(list.begin(), list.end(), member) != 1)
                    return false;
            }
            else if (check == Check::Named)
            {
                if (std::any_of(list.begin(), list.end(), member))
                    return entry->second = true;
            }
            else if (std::string(k) == "allOf" ? !std::all_of(list.begin(), list.end(), member)
                                               : !std::any_of(list.begin(), list.end(), member))
                return false;
        }
        return entry->second = check != Check::Named;
    };
    return test(schema, 0);
}
} // namespace

// The provider has one fixed origin. Store session cookies per caller and
// restrict replay to matching paths at that origin.
struct OpenAPIProvider::CookieJar
{
    struct Entry
    {
        std::string owner, name, path, value;
        std::time_t expires;
    };
    std::mutex mutex;
    std::vector<Entry> entries;

    std::vector<Entry> read(const std::string& owner, const std::string& path)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto now = std::time(nullptr);
        entries.erase(std::remove_if(entries.begin(), entries.end(),
                                     [&](const Entry& item) { return item.expires <= now; }),
                      entries.end());
        std::vector<Entry> result;
        for (const auto& item : entries)
            if (item.owner == owner && path.rfind(item.path, 0) == 0 &&
                (item.path.back() == '/' || path.size() == item.path.size() ||
                 path[item.path.size()] == '/'))
                result.push_back(item);
        std::stable_sort(result.begin(), result.end(), [](const Entry& a, const Entry& b)
                         { return a.path.size() > b.path.size(); });
        return result;
    }

    void store(const std::string& owner, const ParsedBaseUrl& url, const std::string& path,
               const std::string& header)
    {
        if (header.size() > 4096 || header.find_first_of("\r\n\0", 0, 3) != std::string::npos)
            return;
        std::istringstream parts(header);
        std::string part;
        if (!std::getline(parts, part, ';'))
            return;
        auto split = part.find('=');
        if (split == std::string::npos)
            return;
        Entry entry{owner, trim(part.substr(0, split)), path.substr(0, path.rfind('/')),
                    trim(part.substr(split + 1)), (std::numeric_limits<std::time_t>::max)()};
        if (entry.name.empty() || entry.name.find_first_of(" \t,") != std::string::npos)
            return;
        if (entry.path.empty())
            entry.path = "/";
        bool secure = false, domain = false, root = false;
        std::optional<long long> age;
        while (std::getline(parts, part, ';'))
        {
            split = part.find('=');
            const auto key = lower(trim(part.substr(0, split)));
            auto value = split == std::string::npos ? std::string{} : trim(part.substr(split + 1));
            if (key == "domain")
            {
                domain = true;
                if (value.rfind(".", 0) == 0)
                    value.erase(0, 1);
                if (lower(value) != lower(url.host))
                    return;
            }
            if (key == "path" && value.rfind("/", 0) == 0)
            {
                entry.path = value;
                root = value == "/";
            }
            if (key == "secure")
                secure = true;
            if (key == "max-age")
            {
                long long seconds;
                auto last = value.data() + value.size();
                auto parsed = std::from_chars(value.data(), last, seconds);
                if (parsed.ec == std::errc() && parsed.ptr == last)
                    age = seconds;
            }
            if (key == "expires")
            {
                std::tm time{};
                std::istringstream date(value);
                date.imbue(std::locale::classic());
                if (date >> std::get_time(&time, "%a, %d %b %Y %H:%M:%S GMT"))
                {
#ifdef _WIN32
                    entry.expires = _mkgmtime(&time);
#else
                    entry.expires = timegm(&time);
#endif
                }
            }
        }
        if (secure && url.scheme != "https")
            return;
        if (entry.name.rfind("__Host-", 0) == 0 && (!secure || !root || domain))
            return;
        if (entry.name.rfind("__Secure-", 0) == 0 && !secure)
            return;
        auto now = std::time(nullptr);
        if (age)
            entry.expires = now + std::clamp(*age, 0LL, 34560000LL);
        std::lock_guard<std::mutex> lock(mutex);
        entries.erase(std::remove_if(entries.begin(), entries.end(),
                                     [&](const Entry& item)
                                     {
                                         return item.owner == owner && item.path == entry.path &&
                                                item.name == entry.name;
                                     }),
                      entries.end());
        if (entry.expires <= now)
            return;
        if (entries.size() >= 1024)
            entries.erase(entries.begin());
        entries.push_back(std::move(entry));
    }
};

OpenAPIProvider::OpenAPIProvider(Json openapi_spec, std::optional<std::string> base_url)
    : OpenAPIProvider(std::move(openapi_spec), std::move(base_url), Options{})
{
}

OpenAPIProvider::OpenAPIProvider(Json openapi_spec, std::optional<std::string> base_url,
                                 Options options)
    : openapi_spec_(std::move(openapi_spec)), options_(std::move(options))
{
    if (!openapi_spec_.is_object())
        throw ValidationError("OpenAPI specification must be a JSON object");

    if (!base_url)
    {
        if (openapi_spec_.contains("servers") && openapi_spec_["servers"].is_array() &&
            !openapi_spec_["servers"].empty() && openapi_spec_["servers"][0].is_object() &&
            openapi_spec_["servers"][0].contains("url") &&
            openapi_spec_["servers"][0]["url"].is_string())
        {
            std::string url = openapi_spec_["servers"][0]["url"].get<std::string>();
            // Expand `{varName}` placeholders using the
            // declared server variables' defaults so specs like
            //   servers: [{url: "{protocol}://api.example.com",
            //              variables: {protocol: {default: "https"}}}]
            // are rendered to a valid base URL instead of leaving curly-brace placeholders.
            const auto& srv = openapi_spec_["servers"][0];
            if (srv.contains("variables") && srv["variables"].is_object())
            {
                for (auto it = srv["variables"].cbegin(); it != srv["variables"].cend(); ++it)
                {
                    if (!it.value().is_object() || !it.value().contains("default"))
                        continue;
                    const auto& dv = it.value()["default"];
                    std::string repl;
                    if (dv.is_string())
                        repl = dv.get<std::string>();
                    else
                        repl = dv.dump();
                    const std::string placeholder = "{" + it.key() + "}";
                    size_t pos = 0;
                    while ((pos = url.find(placeholder, pos)) != std::string::npos)
                    {
                        url.replace(pos, placeholder.size(), repl);
                        pos += repl.size();
                    }
                }
            }
            base_url = std::move(url);
        }
    }
    if (!base_url || base_url->empty())
        throw ValidationError("OpenAPIProvider requires base_url or servers[0].url in spec");

    base_url_ = *base_url;
    if (openapi_spec_.contains("info") && openapi_spec_["info"].is_object() &&
        openapi_spec_["info"].contains("version") && openapi_spec_["info"]["version"].is_string())
        spec_version_ = openapi_spec_["info"]["version"].get<std::string>();

    auto jar = std::make_shared<CookieJar>();
    routes_ = parse_routes();
    for (const auto& route : routes_)
    {
        tools::Tool tool(route.tool_name, route.input_schema, route.output_schema,
                         [url = base_url_, options = options_, route, jar](const Json& args)
                         { return invoke_route(route, args, url, options, *jar); });
        if (route.description && !route.description->empty())
            tool.set_description(*route.description);
        if (spec_version_)
            tool.set_version(*spec_version_);
        tools_.push_back(std::move(tool));
    }
}

OpenAPIProvider OpenAPIProvider::from_file(const std::string& file_path,
                                           std::optional<std::string> base_url)
{
    return from_file(file_path, std::move(base_url), Options{});
}

OpenAPIProvider OpenAPIProvider::from_file(const std::string& file_path,
                                           std::optional<std::string> base_url, Options options)
{
    std::ifstream in(std::filesystem::path(file_path), std::ios::binary);
    if (!in)
        throw ValidationError("Unable to open OpenAPI file: " + file_path);

    std::ostringstream ss;
    ss << in.rdbuf();
    Json spec;
    try
    {
        spec = Json::parse(ss.str());
    }
    catch (const std::exception& e)
    {
        throw ValidationError("Invalid OpenAPI JSON: " + std::string(e.what()));
    }
    return OpenAPIProvider(std::move(spec), std::move(base_url), std::move(options));
}

std::string OpenAPIProvider::slugify(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    bool prev_us = false;
    for (unsigned char c : text)
    {
        if (std::isalnum(c))
        {
            out.push_back(static_cast<char>(std::tolower(c)));
            prev_us = false;
        }
        else if (!prev_us)
        {
            out.push_back('_');
            prev_us = true;
        }
    }
    while (!out.empty() && out.front() == '_')
        out.erase(out.begin());
    while (!out.empty() && out.back() == '_')
        out.pop_back();
    if (out.empty())
        out = "openapi_tool";
    return out;
}

std::string OpenAPIProvider::normalize_method(const std::string& method)
{
    std::string upper = method;
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return upper;
}

std::vector<OpenAPIProvider::RouteDefinition> OpenAPIProvider::parse_routes() const
{
    if (!openapi_spec_.contains("paths") || !openapi_spec_["paths"].is_object())
        throw ValidationError("OpenAPI specification is missing 'paths' object");

    const auto input_defs = definitions(openapi_spec_, false);
    const auto output_defs = definitions(openapi_spec_, true);
    std::vector<RouteDefinition> routes;
    std::unordered_map<std::string, int> name_counts;
    static const std::vector<std::string> methods = {"get", "post", "put", "patch", "delete"};

    for (const auto& [path, path_obj] : openapi_spec_["paths"].items())
    {
        if (!path_obj.is_object())
            continue;

        Json path_params = Json::array();
        if (path_obj.contains("parameters") && path_obj["parameters"].is_array())
            path_params = path_obj["parameters"];

        for (const auto& method : methods)
        {
            if (!path_obj.contains(method) || !path_obj[method].is_object())
                continue;

            const auto& op = path_obj[method];
            RouteDefinition route;
            route.method = normalize_method(method);
            route.path = path;

            const std::string operation_id = op.value("operationId", "");
            std::string base_name = operation_id;
            if (base_name.empty())
                base_name = method + "_" + path;
            auto it = options_.mcp_names.find(operation_id);
            if (!operation_id.empty() && it != options_.mcp_names.end() && !it->second.empty())
                base_name = it->second;
            base_name = slugify(base_name);

            int& count = name_counts[base_name];
            ++count;
            route.tool_name = count == 1 ? base_name : base_name + "_" + std::to_string(count);

            if (op.contains("description") && op["description"].is_string())
                route.description = op["description"].get<std::string>();
            else if (op.contains("summary") && op["summary"].is_string())
                route.description = op["summary"].get<std::string>();

            Json properties = Json::object();
            Json required = Json::array();

            struct ParsedParameter
            {
                std::string name;
                std::string location;
                Json schema;
                bool required{false};
                std::string style;           // OpenAPI serialization style
                std::optional<bool> explode; // OpenAPI explode override
            };

            std::vector<ParsedParameter> parsed_parameters;
            std::vector<std::string> parameter_order;
            std::unordered_map<std::string, size_t> parameter_indices;

            auto consume_parameters = [&](const Json& params)
            {
                if (!params.is_array())
                    return;
                for (const auto& raw : params)
                {
                    const auto& param = resolve(raw, openapi_spec_);
                    if (!param.is_object() || !param.contains("name") ||
                        !param["name"].is_string() || !param.contains("in") ||
                        !param["in"].is_string())
                        continue;

                    const std::string param_name = param["name"].get<std::string>();
                    const std::string location = param["in"].get<std::string>();
                    if (location != "path" && location != "query" && location != "cookie" &&
                        location != "header")
                        continue;

                    Json schema = Json{{"type", "string"}};
                    if (param.contains("schema") && param["schema"].is_object())
                        schema = param["schema"];
                    convert_schema(schema, openapi_spec_, false);
                    if (param.contains("description") && param["description"].is_string() &&
                        (!schema.contains("description") || !schema["description"].is_string()))
                        schema["description"] = param["description"];
                    if (param.contains("example") && !param["example"].is_null() &&
                        schema.is_object())
                    {
                        schema.erase("examples");
                        schema["example"] = param["example"];
                    }

                    ParsedParameter parsed_param{
                        param_name,
                        location,
                        schema,
                        param.value("required", false),
                    };
                    // Capture per-param style/explode overrides.
                    if (param.contains("style") && param["style"].is_string())
                        parsed_param.style = param["style"].get<std::string>();
                    if (param.contains("explode") && param["explode"].is_boolean())
                        parsed_param.explode = param["explode"].get<bool>();

                    const std::string key = location + ":" + param_name;
                    auto existing = parameter_indices.find(key);
                    if (existing == parameter_indices.end())
                    {
                        parameter_indices[key] = parsed_parameters.size();
                        parameter_order.push_back(key);
                        parsed_parameters.push_back(std::move(parsed_param));
                    }
                    else
                    {
                        parsed_parameters[existing->second] = std::move(parsed_param);
                    }
                }
            };

            consume_parameters(path_params);
            if (op.contains("parameters"))
                consume_parameters(op["parameters"]);

            // A parameter whose name matches the whole-body argument, or another
            // parameter's name, becomes `name__location` so neither is lost.
            bool has_body_schema = false;
            if (op.contains("requestBody"))
            {
                const auto& body = resolve(op["requestBody"], openapi_spec_);
                if (body.contains("content") && body["content"].is_object())
                    for (const auto& [ct, media] : body["content"].items())
                        if ((json_media(media_type(ct)) ||
                             ct == "application/x-www-form-urlencoded" ||
                             ct == "multipart/form-data") &&
                            media.contains("schema") && media["schema"].is_object())
                            has_body_schema = true;
            }
            std::unordered_map<std::string, int> name_counts_by_param;
            for (const auto& key : parameter_order)
                ++name_counts_by_param[parsed_parameters[parameter_indices[key]].name];

            std::unordered_set<std::string> required_names;
            for (const auto& key : parameter_order)
            {
                const auto& parsed_param = parsed_parameters[parameter_indices[key]];
                std::string arg_name = parsed_param.name;
                if ((has_body_schema && arg_name == "body") || properties.contains(arg_name) ||
                    name_counts_by_param[parsed_param.name] > 1)
                {
                    arg_name = parsed_param.name + "__" + parsed_param.location;
                    while (properties.contains(arg_name) || name_counts_by_param.count(arg_name))
                        arg_name += "_";
                    route.param_arg_names[key] = arg_name;
                }
                properties[arg_name] = parsed_param.schema;

                if (parsed_param.required && required_names.insert(arg_name).second)
                    required.push_back(arg_name);

                if (parsed_param.location == "path")
                {
                    route.path_params.push_back(parsed_param.name);
                    route.path_param_explode[parsed_param.name] =
                        parsed_param.explode.value_or(false);
                    if (parsed_param.style == "label" || parsed_param.style == "matrix")
                        route.path_param_style[parsed_param.name] = parsed_param.style;
                }
                else if (parsed_param.location == "cookie")
                {
                    route.cookie_params.push_back(parsed_param.name);
                    route.cookie_param_meta[parsed_param.name] = {parsed_param.style,
                                                                  parsed_param.explode};
                }
                else if (parsed_param.location == "header")
                    route.header_params.push_back(parsed_param.name);
                else
                {
                    route.query_params.push_back(parsed_param.name);
                    if (!parsed_param.style.empty() || parsed_param.explode.has_value())
                        route.query_param_meta[parsed_param.name] =
                            ParameterMeta{parsed_param.style, parsed_param.explode};
                }
            }

            if (op.contains("requestBody") && op["requestBody"].is_object())
            {
                const auto& request_body = resolve(op["requestBody"], openapi_spec_);
                if (request_body.contains("content") && request_body["content"].is_object())
                {
                    const auto& content = request_body["content"];
                    auto take_schema = [&](const std::string& ct) -> bool
                    {
                        if (!content.contains(ct) || !content[ct].is_object())
                            return false;
                        if (!content[ct].contains("schema") || !content[ct]["schema"].is_object())
                            return false;
                        const auto& original = content[ct]["schema"];
                        auto body = original;
                        convert_schema(body, openapi_spec_, false);
                        if (body.contains("$ref"))
                        {
                            auto root = Json{{"$defs", input_defs}};
                            auto resolved = resolve(body, root);
                            body = std::move(resolved);
                        }
                        route.body_schema = body;
                        const bool flatten =
                            body.contains("properties") && body["properties"].is_object() &&
                            !body["properties"].empty() && !body.contains("anyOf") &&
                            !body.contains("oneOf") && !body.contains("allOf") &&
                            (!body.contains("type") || body["type"] == "object");
                        if (flatten)
                        {
                            for (const auto& [field, prop] : body["properties"].items())
                            {
                                std::string arg = field;
                                if (properties.contains(arg))
                                    arg += "__body";
                                while (properties.contains(arg))
                                    arg += "_";
                                properties[arg] = prop;
                                route.body_arg_names[arg] = field;
                                if (body.contains("required") &&
                                    std::find(body["required"].begin(), body["required"].end(),
                                              Json(field)) != body["required"].end())
                                    required.push_back(arg);
                            }
                            route.extra_body_properties =
                                json_media(media_type(ct)) &&
                                original.contains("additionalProperties") &&
                                (original["additionalProperties"] == true ||
                                 original["additionalProperties"].is_object());
                        }
                        else
                        {
                            properties["body"] = body;
                            if (request_body.value("required", false))
                            {
                                required.push_back("body");
                                route.required_object_body = body.contains("type") &&
                                                             body["type"] == "object" &&
                                                             json_media(media_type(ct));
                            }
                        }
                        if (content[ct].contains("encoding") && content[ct]["encoding"].is_object())
                            route.multipart_encoding = content[ct]["encoding"];
                        route.request_content_type = ct;
                        route.has_json_body = true;
                        route.has_multipart_body = (ct == "multipart/form-data");
                        return true;
                    };
                    if (!take_schema("application/json"))
                    {
                        for (const auto& [key, entry] : content.items())
                            if (json_media(media_type(key)) && take_schema(key))
                                break;
                        if (!route.has_json_body &&
                            !take_schema("application/x-www-form-urlencoded"))
                            take_schema("multipart/form-data");
                    }
                }
            }

            route.input_schema = Json{
                {"type", "object"},
                {"properties", properties},
                {"required", required},
            };

            if (!input_defs.empty())
                route.input_schema["$defs"] = input_defs;
            if (route.extra_body_properties)
                route.input_schema["additionalProperties"] =
                    route.body_schema["additionalProperties"];
            route.output_schema =
                success_schema(op.value("responses", Json::object()), openapi_spec_, output_defs);

            if (!options_.validate_output && !route.output_schema.is_null())
                route.output_schema = Json{{"type", "object"}, {"additionalProperties", true}};

            routes.push_back(std::move(route));
        }
    }

    return routes;
}

Json OpenAPIProvider::invoke_route(const RouteDefinition& route, const Json& arguments,
                                   const std::string& base_url, const Options& options,
                                   CookieJar& jar)
{
    const auto parsed = parse_base_url(base_url);

    auto arg_name = [&](const std::string& location, const std::string& name)
    {
        auto it = route.param_arg_names.find(location + ":" + name);
        return it == route.param_arg_names.end() ? name : it->second;
    };

    std::vector<CookieJar::Entry> stored;
    auto check_argument =
        [&](const std::string& location, const std::string& name, bool exploded = false)
    {
        const auto arg = arg_name(location, name);
        if (!arguments.contains(arg) || !arguments[arg].is_object())
            return;
        const auto& schema = route.input_schema.at("properties").at(arg);
        if (!check_schema(route.input_schema, schema, Check::Object))
            throw ValidationError("Unexpected object for " + location + " parameter '" + name +
                                  "'");
        if (!exploded)
            return;
        auto base = [](const std::string& key) { return lower(key.substr(0, key.find('['))); };
        std::unordered_set<std::string> taken;
        for (const auto& other : location == "query" ? route.query_params : route.cookie_params)
            if (other != name)
                taken.insert(base(other));
        if (location == "cookie")
            for (const auto& [other, unused] : options.cookies)
                if (other != name)
                    taken.insert(base(other));
        if (location == "cookie")
            for (const auto& item : stored)
                if (item.name != name)
                    taken.insert(base(item.name));
        for (const auto& [key, unused] : arguments[arg].items())
        {
            if (check_schema(route.input_schema, schema, Check::Named, key))
                continue;
            if (!check_schema(route.input_schema, schema, Check::Extra, key))
                throw ValidationError("Unknown property '" + key + "' in " + location +
                                      " parameter '" + name + "'");
            if (taken.count(base(key)))
                throw ValidationError("Property '" + key + "' in " + location + " parameter '" +
                                      name + "' would set another " + location + " parameter");
        }
    };
    std::string resolved_path = route.path;
    for (const auto& param : route.path_params)
    {
        check_argument("path", param);
        const auto arg = arg_name("path", param);
        if (!arguments.contains(arg) || arguments.at(arg).is_null())
            throw ValidationError("Missing required path parameter: " + param);
        const std::string placeholder = "{" + param + "}";
        auto explode_it = route.path_param_explode.find(param);
        const bool explode = explode_it != route.path_param_explode.end() && explode_it->second;
        auto value =
            simple_path_segment(param, arguments.at(arg), explode, options.allow_path_slashes);
        if (auto style_it = route.path_param_style.find(param);
            style_it != route.path_param_style.end())
            value =
                restyle_path_segment(param, arguments.at(arg), value, style_it->second, explode);
        size_t pos = std::string::npos;
        while ((pos = resolved_path.find(placeholder)) != std::string::npos)
            resolved_path.replace(pos, placeholder.size(), value);
    }

    std::string cookie_path = parsed.base_path + resolved_path;
    if (cookie_path.empty() || cookie_path.front() != '/')
        cookie_path = "/" + cookie_path;
    auto scope = server::current_request_scope();
    auto owner = scope ? server::session_scope_key(*scope) : std::optional<std::string>{"local"};
    if (owner)
    {
        *owner = Json::array({*owner, server::current_principal().value_or("")}).dump();
        stored = jar.read(*owner, cookie_path);
    }

    httplib::Headers headers;
    for (const auto& name : route.header_params)
    {
        auto arg = arg_name("header", name);
        if (!arguments.contains(arg) || arguments[arg].is_null())
            continue;
        check_argument("header", name);
        auto value = to_string_value(arguments[arg]);
        const auto key = lower(name);
        if (name.empty() ||
            name.find_first_not_of(
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_~|") !=
                std::string::npos ||
            value.find_first_of("\r\n\0", 0, 3) != std::string::npos || key == "content-length" ||
            key == "transfer-encoding" || key == "host" || key == "cookie" || key == "connection")
            throw ValidationError("Invalid OpenAPI request header");
        headers.emplace(name, value);
    }
    std::unordered_set<std::string> supplied;
    std::string cookies;
    auto add_cookie = [&](const std::string& name, const std::string& encoded)
    {
        if (!cookies.empty())
            cookies += "; ";
        supplied.insert(name);
        cookies += cookie_encode(name, false) + "=" + encoded;
    };
    for (const auto& name : route.cookie_params)
    {
        auto arg = arg_name("cookie", name);
        if (!arguments.contains(arg) || arguments[arg].is_null())
            continue;
        const auto& value = arguments[arg];
        const auto& meta = route.cookie_param_meta.at(name);
        const bool explode = meta.explode.value_or(true);
        check_argument("cookie", name, explode);
        if (!value.is_structured())
            add_cookie(name, cookie_encode(to_string_value(value), true));
        else
        {
            std::string joined;
            for (const auto& [key, item] : value.items())
            {
                if (item.is_structured())
                    throw ValidationError("Cookie values must be scalars");
                auto encoded = cookie_encode(to_string_value(item), explode);
                if (explode)
                    add_cookie(value.is_object() ? key : name, encoded);
                else
                {
                    if (!joined.empty())
                        joined += ",";
                    if (value.is_object())
                        joined += cookie_encode(key, false) + ",";
                    joined += encoded;
                }
            }
            if (!explode && !value.empty())
                add_cookie(name, joined);
        }
    }
    std::string defaults;
    auto append_default = [&](const std::string& key, const std::string& value)
    {
        if (!defaults.empty())
            defaults += "; ";
        defaults += key + "=" + value;
    };
    for (const auto& item : stored)
        append_default(item.name, item.value);
    for (const auto& [name, value] : options.cookies)
        if (!supplied.count(name))
            append_default(cookie_encode(name, false), cookie_encode(value, true));
    if (!defaults.empty())
        cookies = defaults + (cookies.empty() ? "" : "; " + cookies);
    if (!cookies.empty())
        headers.emplace("Cookie", cookies);

    std::ostringstream query;
    bool first = true;
    auto append_pair = [&](const std::string& key, const std::string& val)
    {
        query << (first ? "?" : "&");
        first = false;
        query << url_encode_component(key) << "=" << url_encode_component(val);
    };
    // Honor per-parameter OpenAPI style/explode. Defaults are style=form, explode=true (repeat
    // the key for arrays; expand properties for objects). With explode=false, values are joined
    // by the style delimiter: form=',', spaceDelimited=' ', pipeDelimited='|'.
    auto style_delimiter = [](const std::string& style) -> std::string
    {
        if (style == "spaceDelimited")
            return " ";
        if (style == "pipeDelimited")
            return "|";
        return ","; // form + default
    };
    for (const auto& param : route.query_params)
    {
        const auto arg = arg_name("query", param);
        if (!arguments.contains(arg) || arguments[arg].is_null())
            continue;
        const auto& val = arguments.at(arg);

        bool explode = true;
        std::string style = "form";
        auto meta_it = route.query_param_meta.find(param);
        if (meta_it != route.query_param_meta.end())
        {
            if (!meta_it->second.style.empty())
                style = meta_it->second.style;
            if (meta_it->second.explode.has_value())
                explode = *meta_it->second.explode;
            // Delimited array styles default to explode=false.
            else if (val.is_array() && (style == "pipeDelimited" || style == "spaceDelimited"))
                explode = false;
        }
        check_argument("query", param, explode && style != "deepObject");
        const std::string delim = style_delimiter(style);

        if (val.is_array())
        {
            if (val.empty())
                continue;
            if (explode)
            {
                // explode=true: emit each element as a separate key=value pair.
                for (const auto& el : val)
                    append_pair(param, to_string_value(el));
            }
            else
            {
                // explode=false: join elements with the style delimiter (single pair).
                std::string joined;
                bool joined_first = true;
                for (const auto& el : val)
                {
                    if (!joined_first)
                        joined += delim;
                    joined_first = false;
                    joined += to_string_value(el);
                }
                append_pair(param, joined);
            }
        }
        else if (val.is_object())
        {
            if (val.empty())
                continue;
            if (explode)
            {
                // explode=true: each property becomes its own key=value pair.
                // deepObject keeps the parent parameter name as `param[prop]`; form style
                // emits a bare prop.
                for (auto it = val.cbegin(); it != val.cend(); ++it)
                {
                    std::string property_name =
                        (style == "deepObject") ? (param + "[" + it.key() + "]") : it.key();
                    append_pair(property_name, to_string_value(it.value()));
                }
            }
            else
            {
                // explode=false: flatten to "k<delim>v<delim>k<delim>v" under the param name.
                std::string joined;
                bool joined_first = true;
                for (auto it = val.cbegin(); it != val.cend(); ++it)
                {
                    if (!joined_first)
                        joined += delim;
                    joined_first = false;
                    joined += it.key();
                    joined += delim;
                    joined += to_string_value(it.value());
                }
                append_pair(param, joined);
            }
        }
        else
        {
            append_pair(param, to_string_value(val));
        }
    }

    std::string target = parsed.base_path + resolved_path + query.str();
    if (target.empty() || target.front() != '/')
        target = "/" + target;

    std::string body;
    httplib::MultipartFormDataItems mp_items;
    // Dispatch on declared request-body content type. application/x-www-form-urlencoded →
    // form-encode body arguments (object only); multipart/form-data → build multipart parts
    // and let httplib own the boundary + Content-Type. JSON path unchanged.
    const std::string& ct = route.request_content_type;
    std::optional<Json> payload;
    if (route.has_json_body)
    {
        if (route.body_arg_names.empty())
        {
            if (arguments.contains("body") &&
                (!arguments["body"].is_null() ||
                 (json_media(media_type(ct)) &&
                  check_schema(route.input_schema, route.body_schema, Check::Null))))
                payload = arguments["body"];
            else if (route.required_object_body)
                payload = Json::object();
        }
        else
        {
            Json fields = Json::object();
            const auto& props = route.input_schema.at("properties");
            // Keep accepting a nested body supplied by existing callers.
            if (!props.contains("body") && arguments.contains("body") &&
                arguments["body"].is_object())
                fields = arguments["body"];
            for (const auto& [arg, value] : arguments.items())
            {
                if (value.is_null())
                {
                    if (!json_media(media_type(ct)))
                        continue;
                    if (props.contains(arg))
                    {
                        if (!check_schema(route.input_schema, props[arg], Check::Null))
                            continue;
                    }
                    else if (!route.extra_body_properties ||
                             !check_schema(route.input_schema,
                                           route.body_schema.at("additionalProperties"),
                                           Check::Null))
                        continue;
                }
                const auto it = route.body_arg_names.find(arg);
                if (it != route.body_arg_names.end())
                    fields[it->second] = value;
                else if (route.extra_body_properties && !props.contains(arg) && arg != "_meta" &&
                         !(arg == "body" && value.is_object()))
                    fields[arg] = value;
            }
            if (!fields.empty())
                payload = std::move(fields);
        }
    }
    if (route.has_multipart_body && payload && payload->is_object())
    {
        // Scalars become plain form fields
        // (stringified — booleans as true/false); {filename, content} objects (optionally
        // {contentType}) become file parts. httplib generates the multipart/form-data boundary.
        for (auto it = payload->cbegin(); it != payload->cend(); ++it)
        {
            const auto& v = it.value();
            const Json encoding = route.multipart_encoding.value(it.key(), Json::object());
            const auto content_type = encoding.value("contentType", "application/json");
            const bool file = v.is_object() && v.contains("content") && v.contains("filename");
            bool objects =
                v.is_array() && !v.empty() &&
                std::all_of(v.begin(), v.end(), [](const Json& item) { return item.is_object(); });
            if (v.is_array() && v.empty() && route.body_schema.contains("properties") &&
                route.body_schema["properties"].contains(it.key()))
            {
                const auto& field =
                    resolve(route.body_schema["properties"][it.key()], route.input_schema);
                if (field.contains("items"))
                {
                    const auto& item = resolve(field["items"], route.input_schema);
                    objects = item.contains("properties") ||
                              (item.contains("type") && item["type"] == "object");
                }
            }
            if (!file && (v.is_object() || objects) && json_media(media_type(content_type)))
            {
                auto append = [&](const Json& value)
                {
                    httplib::MultipartFormData part;
                    part.name = it.key();
                    part.content = value.dump();
                    part.content_type = content_type;
                    mp_items.push_back(std::move(part));
                };
                if (objects && !v.empty())
                    for (const auto& item : v)
                        append(item);
                else
                    append(v);
                continue;
            }
            // A string array under the default encoding repeats the field once per item
            if (v.is_array() && !v.empty() &&
                std::all_of(v.begin(), v.end(), [](const Json& i) { return i.is_string(); }) &&
                uses_default_multipart_encoding(route.multipart_encoding.value(it.key(), Json())))
            {
                for (const auto& item : v)
                {
                    httplib::MultipartFormData repeated;
                    repeated.name = it.key();
                    repeated.content = item.get<std::string>();
                    mp_items.push_back(std::move(repeated));
                }
                continue;
            }
            httplib::MultipartFormData part;
            part.name = it.key();
            if (v.is_object() && v.contains("content") && v.contains("filename"))
            {
                part.filename = to_string_value(v["filename"]);
                part.content = v["content"].is_string() ? v["content"].get<std::string>()
                                                        : to_string_value(v["content"]);
                if (v.contains("contentType") && v["contentType"].is_string())
                    part.content_type = v["contentType"].get<std::string>();
            }
            else
            {
                part.content = to_string_value(v);
            }
            mp_items.push_back(std::move(part));
        }
    }
    else if (route.has_json_body && payload)
    {
        if (ct == "application/x-www-form-urlencoded" && payload->is_object())
        {
            std::ostringstream form;
            bool form_first = true;
            for (auto it = payload->cbegin(); it != payload->cend(); ++it)
            {
                if (!form_first)
                    form << "&";
                form_first = false;
                form << url_encode_component(it.key()) << "="
                     << url_encode_component(to_string_value(it.value()));
            }
            body = form.str();
        }
        else
        {
            body = payload->dump();
        }
    }

    // Single dispatch shared by http/https (generic over Client/SSLClient). When the route
    // declares multipart/form-data and there is a body, use httplib's multipart Post/Put
    // overload so it owns the boundary; otherwise the string-body overloads (JSON / form / GET).
    const bool use_multipart = route.has_multipart_body && !mp_items.empty();
    auto dispatch = [&](auto& client) -> httplib::Result
    {
        client.set_follow_location(headers.empty());
        client.set_default_headers(headers);
        // The target is already percent-encoded; httplib's own pass would turn the
        // simple-style ',' separators into %2C.
        client.set_url_encode(false);
        client.set_connection_timeout(30, 0);
        client.set_read_timeout(30, 0);

        const auto& m = route.method;
        if (use_multipart && (m == "POST" || m == "PUT"))
        {
            if (m == "POST")
                return client.Post(target.c_str(), mp_items);
            return client.Put(target.c_str(), mp_items);
        }
        if (m == "GET")
            return client.Get(target.c_str());
        else if (m == "POST")
            return client.Post(target.c_str(), body, ct.c_str());
        else if (m == "PUT")
            return client.Put(target.c_str(), body, ct.c_str());
        else if (m == "PATCH")
            return client.Patch(target.c_str(), body, ct.c_str());
        else if (m == "DELETE")
            return client.Delete(target.c_str(), body, ct.c_str());
        throw ValidationError("Unsupported OpenAPI HTTP method: " + route.method);
    };

    httplib::Result response;
    if (parsed.scheme == "http")
    {
        httplib::Client client(parsed.host, parsed.port);
        response = dispatch(client);
    }
    else
    {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        httplib::SSLClient client(parsed.host, parsed.port);
        response = dispatch(client);
#else
        throw ValidationError(
            "OpenAPIProvider https:// requires CPPHTTPLIB_OPENSSL_SUPPORT at build time");
#endif
    }

    if (!response)
        throw TransportError("OpenAPI HTTP request failed for " + route.method + " " + target);

    if (owner && response->location.empty())
        for (const auto& [name, value] : response->headers)
            if (lower(name) == "set-cookie")
                jar.store(*owner, parsed, cookie_path, value);
    if (response->status < 200 || response->status >= 300)
        throw std::runtime_error("OpenAPI route returned HTTP " + std::to_string(response->status));

    return response_value(*response, route.output_schema,
                          parsed.scheme + "://" + parsed.host +
                              ((parsed.scheme == "http" && parsed.port == 80) ||
                                       (parsed.scheme == "https" && parsed.port == 443)
                                   ? std::string()
                                   : ":" + std::to_string(parsed.port)) +
                              target);
}

std::vector<tools::Tool> OpenAPIProvider::list_tools() const
{
    return tools_;
}

std::optional<tools::Tool> OpenAPIProvider::get_tool(const std::string& name) const
{
    for (const auto& tool : tools_)
        if (tool.name() == name)
            return tool;
    return std::nullopt;
}

} // namespace fastmcpp::providers
