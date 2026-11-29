#include "fastmcpp/mcp/envelope.hpp"

#include "../internal/pyjson.hpp"
#include "../internal/pyurl.hpp"
#include "fastmcpp/protocol.hpp"
#include "fastmcpp/util/pagination.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string_view>
#include <vector>

namespace fastmcpp::mcp
{

namespace
{

constexpr const char* kB64Prefix = "=?base64?";
constexpr const char* kB64Suffix = "?=";

bool is_sentinel(const std::string& v)
{
    const std::string prefix = kB64Prefix;
    const std::string suffix = kB64Suffix;
    return v.size() >= prefix.size() + suffix.size() && v.compare(0, prefix.size(), prefix) == 0 &&
           v.compare(v.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool is_valid_utf8(const std::string& s)
{
    size_t i = 0;
    while (i < s.size())
    {
        const auto c = static_cast<unsigned char>(s[i]);
        size_t len;
        uint32_t cp;
        if (c < 0x80)
        {
            ++i;
            continue;
        }
        if ((c & 0xE0) == 0xC0)
        {
            len = 2;
            cp = c & 0x1F;
        }
        else if ((c & 0xF0) == 0xE0)
        {
            len = 3;
            cp = c & 0x0F;
        }
        else if ((c & 0xF8) == 0xF0)
        {
            len = 4;
            cp = c & 0x07;
        }
        else
            return false;
        if (i + len > s.size())
            return false;
        for (size_t k = 1; k < len; ++k)
        {
            const auto cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        // Overlong forms, surrogates and out-of-range code points are not UTF-8.
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        i += len;
    }
    return true;
}

bool header_safe(const std::string& v)
{
    for (unsigned char c : v)
        if (c < 0x20 || c > 0x7E)
            return false;
    return true;
}

const char* name_key_for(const std::string& method)
{
    if (method == "tools/call" || method == "prompts/get")
        return "name";
    if (method == "resources/read")
        return "uri";
    return nullptr;
}

const std::string* find_header(const HeaderMap& headers, const char* name)
{
    auto it = headers.find(name);
    return it == headers.end() ? nullptr : &it->second;
}

} // namespace

bool has_modern_envelope(const Json& params)
{
    return params.is_object() && params.contains("_meta") && params["_meta"].is_object() &&
           params["_meta"].contains(kProtocolVersionMetaKey);
}

EnvelopeRejection unsupported_protocol_version(const std::string& requested)
{
    Json supported = Json::array();
    for (const auto& v : protocol::kModernVersions)
        supported.push_back(std::string(v));
    return {kUnsupportedProtocolVersion, "Unsupported protocol version",
            Json{{"supported", supported}, {"requested", requested}}};
}

std::variant<Envelope, EnvelopeRejection> classify_request(const Json& body,
                                                           const HeaderMap* headers)
{
    const Json* meta = nullptr;
    if (body.is_object() && body.contains("params") && body["params"].is_object() &&
        body["params"].contains("_meta"))
        meta = &body["params"]["_meta"];

    if (meta == nullptr || !meta->is_object())
        return EnvelopeRejection{
            kInvalidParams,
            std::string("params._meta must be an object carrying the required '") +
                kProtocolVersionMetaKey + "' and '" + kClientCapabilitiesMetaKey +
                "' envelope keys",
            nullptr};

    std::string missing;
    for (const char* key : {kProtocolVersionMetaKey, kClientCapabilitiesMetaKey})
    {
        if (!meta->contains(key))
        {
            if (!missing.empty())
                missing += ", ";
            missing += key;
        }
    }
    if (!missing.empty())
        return EnvelopeRejection{kInvalidParams,
                                 "params._meta is missing the required envelope key(s): " + missing,
                                 nullptr};

    const Json& version = (*meta)[kProtocolVersionMetaKey];

    if (headers != nullptr)
    {
        const std::string* version_header = find_header(*headers, kProtocolVersionHeader);
        if (version_header == nullptr || !version.is_string() ||
            *version_header != version.get<std::string>())
            return EnvelopeRejection{kHeaderMismatch,
                                     std::string(kProtocolVersionHeader) +
                                         " header does not match the request envelope's protocol "
                                         "version",
                                     nullptr};

        const std::string method = body.value("method", std::string());
        const std::string* method_header = find_header(*headers, kMethodHeader);
        if (method_header == nullptr || *method_header != method)
            return EnvelopeRejection{kHeaderMismatch,
                                     std::string(kMethodHeader) +
                                         " header does not match the request body's method",
                                     nullptr};

        if (const char* name_key = name_key_for(method))
        {
            const Json& params = body["params"];
            if (params.contains(name_key) && !params[name_key].is_null())
            {
                const std::string* name_header = find_header(*headers, kNameHeader);
                std::optional<std::string> decoded =
                    name_header ? decode_header_value(*name_header) : std::nullopt;
                if (!decoded || !params[name_key].is_string() ||
                    *decoded != params[name_key].get<std::string>())
                    return EnvelopeRejection{kHeaderMismatch,
                                             std::string(kNameHeader) +
                                                 " header does not match the request body's '" +
                                                 name_key + "' parameter",
                                             nullptr};
            }
        }
    }

    if (!version.is_string())
        return EnvelopeRejection{kInvalidParams,
                                 "the protocol-version envelope value must be a string", nullptr};

    const std::string requested = version.get<std::string>();
    if (!protocol::is_modern(requested))
        return unsupported_protocol_version(requested);

    Envelope env;
    env.protocol_version = requested;
    env.client_info = meta->contains(kClientInfoMetaKey) ? (*meta)[kClientInfoMetaKey] : Json();
    env.client_capabilities = (*meta)[kClientCapabilitiesMetaKey];
    if (meta->contains(kLogLevelMetaKey) && (*meta)[kLogLevelMetaKey].is_string())
        env.log_level = (*meta)[kLogLevelMetaKey].get<std::string>();
    return env;
}

std::optional<std::string> decode_header_value(const std::string& value)
{
    if (!is_sentinel(value))
        return value;
    const size_t prefix = std::char_traits<char>::length(kB64Prefix);
    const size_t suffix = std::char_traits<char>::length(kB64Suffix);
    const std::string payload = value.substr(prefix, value.size() - prefix - suffix);
    if (payload.size() % 4 != 0)
        return std::nullopt;
    const std::string decoded = util::pagination::base64_decode(payload);
    // Canonical round trip rejects bad characters, bad padding and non-zero
    // trailing bits.
    if (util::pagination::base64_encode(decoded) != payload)
        return std::nullopt;
    if (!is_valid_utf8(decoded))
        return std::nullopt;
    return decoded;
}

std::string encode_header_value(const std::string& value)
{
    const bool trimmed = value.empty() || (value.front() != ' ' && value.back() != ' ' &&
                                           value.front() != '\t' && value.back() != '\t');
    if (header_safe(value) && trimmed && !is_sentinel(value))
        return value;
    return std::string(kB64Prefix) + util::pagination::base64_encode(value) + kB64Suffix;
}

int http_status_for_error(int code, int fallback)
{
    switch (code)
    {
    case kParseError:
    case kInvalidRequest:
    case kInvalidParams:
    case kHeaderMismatch:
    case kMissingRequiredClientCapability:
    case kUnsupportedProtocolVersion:
        return 400;
    case kMethodNotFound:
        return 404;
    default:
        return fallback;
    }
}

// ---------------------------------------------------------------------------
// Mcp-Param-* headers
// ---------------------------------------------------------------------------

namespace
{

struct Position
{
    std::optional<PropertyPath> path; ///< nullopt once off the `properties` chain
    const Json* schema;
};

// Every schema position of @p root, as the reference walks them: an explicit
// stack, applicator keywords only, `$ref` never followed.
std::vector<Position> walk_schema_positions(const Json& root)
{
    static const std::set<std::string> single = {"items",
                                                 "contains",
                                                 "unevaluatedItems",
                                                 "additionalProperties",
                                                 "propertyNames",
                                                 "unevaluatedProperties",
                                                 "not",
                                                 "if",
                                                 "then",
                                                 "else",
                                                 "contentSchema"};
    static const std::set<std::string> list = {"allOf", "anyOf", "oneOf", "prefixItems"};
    static const std::set<std::string> map = {"patternProperties", "dependentSchemas", "$defs",
                                              "definitions"};
    std::vector<Position> out;
    std::vector<Position> stack{{PropertyPath{}, &root}};
    while (!stack.empty())
    {
        Position pos = std::move(stack.back());
        stack.pop_back();
        if (!pos.schema->is_object())
            continue;
        out.push_back(pos);
        for (const auto& [kw, val] : pos.schema->items())
        {
            if (kw == "properties" && val.is_object())
            {
                for (const auto& [name, sub] : val.items())
                {
                    std::optional<PropertyPath> child;
                    if (pos.path)
                    {
                        child = *pos.path;
                        child->push_back(name);
                    }
                    stack.push_back({std::move(child), &sub});
                }
            }
            else if (single.count(kw))
            {
                stack.push_back({std::nullopt, &val});
            }
            else if (list.count(kw) && val.is_array())
            {
                for (const auto& sub : val)
                    stack.push_back({std::nullopt, &sub});
            }
            else if (map.count(kw) && val.is_object())
            {
                for (const auto& [name, sub] : val.items())
                {
                    (void)name;
                    stack.push_back({std::nullopt, &sub});
                }
            }
        }
    }
    return out;
}

bool is_rfc9110_token(const std::string& s)
{
    if (s.empty())
        return false;
    for (const char ch : s)
    {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) && c < 0x80)
            continue;
        if (std::string_view("!#$%&'*+-.^_`|~").find(ch) == std::string_view::npos)
            return false;
    }
    return true;
}

std::string py_type_name(const Json& v)
{
    switch (v.type())
    {
    case Json::value_t::boolean:
        return "bool";
    case Json::value_t::number_integer:
    case Json::value_t::number_unsigned:
        return "int";
    case Json::value_t::number_float:
        return "float";
    case Json::value_t::string:
        return "str";
    case Json::value_t::array:
        return "list";
    case Json::value_t::object:
        return "dict";
    default:
        return "NoneType";
    }
}

std::string dotted(const PropertyPath& path)
{
    std::string out;
    for (std::size_t i = 0; i < path.size(); ++i)
        out += (i ? "." : "") + path[i];
    return out;
}

std::string lower(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The value at @p path in @p arguments; null when a step is missing or not an
// object (a JSON null reads as absent too).
const Json* value_at_path(const Json& arguments, const PropertyPath& path)
{
    const Json* node = &arguments;
    for (const auto& key : path)
    {
        if (!node->is_object())
            return nullptr;
        auto it = node->find(key);
        if (it == node->end())
            return nullptr;
        node = &*it;
    }
    return node->is_null() ? nullptr : node;
}

// How a client mirrors @p value into a header, or nullopt when it has no
// rendering (Python's str() of the value).
std::optional<std::string> render_header_scalar(const Json& value)
{
    if (value.is_boolean())
        return value.get<bool>() ? "true" : "false";
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_number_integer())
        return value.dump();
    if (value.is_number_float())
        return internal::pyjson::float_repr(value.get<double>());
    return std::nullopt;
}

// The decimal digits of an integral value, sign first, without leading zeros.
std::string integer_text(const Json& value)
{
    if (value.is_number_integer())
        return value.dump();
    const double d = value.get<double>();
    if (std::fabs(d) < 9.2e18)
        return std::to_string(static_cast<long long>(d));
    char buf[400];
    std::snprintf(buf, sizeof(buf), "%.0f", d);
    return buf;
}

bool canonical_decimal(const std::string& s)
{
    std::size_t i = s.size() > 0 && s[0] == '-' ? 1 : 0;
    const std::size_t whole_begin = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9')
        ++i;
    if (i == whole_begin)
        return false;
    if (i == s.size())
        return true;
    if (s[i] != '.')
        return false;
    const std::size_t frac_begin = ++i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9')
        ++i;
    return i > frac_begin && i == s.size();
}

bool param_value_matches(const Json& prop_type, const Json& value, const std::string& rendered,
                         const std::string& decoded)
{
    const bool integral = value.is_number_integer() ||
                          (value.is_number_float() && std::isfinite(value.get<double>()) &&
                           std::floor(value.get<double>()) == value.get<double>());
    if (prop_type == "integer" && !value.is_boolean() && integral && canonical_decimal(decoded))
    {
        const auto dot = decoded.find('.');
        if (dot != std::string::npos &&
            decoded.find_first_not_of('0', dot + 1) != std::string::npos)
            return false;
        std::string whole = decoded.substr(0, dot);
        const bool negative = !whole.empty() && whole[0] == '-';
        if (negative)
            whole.erase(0, 1);
        const auto nz = whole.find_first_not_of('0');
        whole = nz == std::string::npos ? "0" : whole.substr(nz);
        if (negative && whole != "0")
            whole.insert(0, "-");
        return whole == integer_text(value);
    }
    return decoded == rendered;
}

} // namespace

std::optional<std::string> find_invalid_x_mcp_header(const Json& input_schema)
{
    using internal::pyurl::py_repr;
    std::map<std::string, std::string> seen;
    for (const auto& [path, schema] : walk_schema_positions(input_schema))
    {
        auto it = schema->find(kXMcpHeaderKey);
        if (it == schema->end())
            continue;
        if (!path || path->empty())
            return std::string(kXMcpHeaderKey) +
                   " found at a schema position not reachable via a pure `properties` chain";
        const std::string where = dotted(*path);
        const Json& header = *it;
        if (!header.is_string())
            return "property " + py_repr(where) + ": " + kXMcpHeaderKey +
                   " must be a string, not " + py_type_name(header);
        const std::string token = header.get<std::string>();
        if (!is_rfc9110_token(token))
            return "property " + py_repr(where) + ": " + kXMcpHeaderKey + " " + py_repr(token) +
                   " is not an RFC 9110 token";
        auto type = schema->find("type");
        const Json prop_type = type == schema->end() ? Json() : *type;
        if (!prop_type.is_string())
            return "property " + py_repr(where) + ": " + kXMcpHeaderKey +
                   " is only permitted on integer/string/boolean properties (the type keyword "
                   "is " +
                   py_type_name(prop_type) + ", not a string)";
        const std::string t = prop_type.get<std::string>();
        if (t != "string" && t != "integer" && t != "boolean")
            return "property " + py_repr(where) + ": " + kXMcpHeaderKey +
                   " is only permitted on integer/string/boolean properties (got " + py_repr(t) +
                   ")";
        const std::string key = lower(token);
        if (auto prior = seen.find(key); prior != seen.end())
            return std::string(kXMcpHeaderKey) + " " + py_repr(token) + " on property " +
                   py_repr(where) + " duplicates property " + py_repr(prior->second);
        seen[key] = where;
    }
    return std::nullopt;
}

XMcpHeaderMap x_mcp_header_map(const Json& input_schema)
{
    XMcpHeaderMap out;
    for (const auto& [path, schema] : walk_schema_positions(input_schema))
    {
        if (!path || path->empty())
            continue;
        auto it = schema->find(kXMcpHeaderKey);
        if (it == schema->end() || !it->is_string())
            continue;
        // A later position with the same path replaces the earlier one, as a
        // dict keyed by path does.
        auto existing = std::find_if(out.begin(), out.end(),
                                     [&](const auto& entry) { return entry.first == *path; });
        if (existing != out.end())
            existing->second = it->get<std::string>();
        else
            out.emplace_back(*path, it->get<std::string>());
    }
    return out;
}

HeaderList mcp_param_headers(const XMcpHeaderMap& header_map, const Json& arguments)
{
    HeaderList headers;
    for (const auto& [path, token] : header_map)
    {
        const Json* value = value_at_path(arguments, path);
        if (value == nullptr)
            continue;
        auto rendered = render_header_scalar(*value);
        if (!rendered)
            continue;
        const std::string name = kMcpParamHeaderPrefix + token;
        auto it = std::find_if(headers.begin(), headers.end(),
                               [&](const auto& h) { return h.first == name; });
        if (it != headers.end())
            it->second = encode_header_value(*rendered);
        else
            headers.emplace_back(name, encode_header_value(*rendered));
    }
    return headers;
}

std::optional<std::string> validate_mcp_param_headers(const Json& input_schema,
                                                      const Json& arguments,
                                                      const HeaderList& headers)
{
    using internal::pyurl::py_repr;
    if (find_invalid_x_mcp_header(input_schema))
        return std::nullopt;
    std::map<std::string, std::string> folded;
    std::set<std::string> duplicated;
    for (const auto& [name, value] : headers)
    {
        const std::string key = lower(name);
        if (folded.count(key))
            duplicated.insert(key);
        folded[key] = value;
    }
    for (const auto& [path, schema] : walk_schema_positions(input_schema))
    {
        if (!path || path->empty())
            continue;
        auto annotation = schema->find(kXMcpHeaderKey);
        if (annotation == schema->end() || !annotation->is_string())
            continue;
        const std::string header_name = kMcpParamHeaderPrefix + annotation->get<std::string>();
        const std::string key = lower(header_name);
        auto raw = folded.find(key);
        const bool present = raw != folded.end();
        const Json* value = value_at_path(arguments, *path);
        const std::string argument = py_repr(dotted(*path));
        if (present && duplicated.count(key))
            return header_name + " header appears more than once";
        if (value == nullptr)
        {
            if (present)
                return header_name + " header is present but the request body's " + argument +
                       " argument is absent";
            continue;
        }
        auto rendered = render_header_scalar(*value);
        if (!rendered)
        {
            if (present)
                return header_name + " header does not match the request body's " + argument +
                       " argument";
            continue;
        }
        if (!present)
            return header_name + " header is missing but the request body's " + argument +
                   " argument is present";
        auto decoded = decode_header_value(raw->second);
        if (!decoded)
            return header_name + " header carries a malformed base64 sentinel value";
        auto type = schema->find("type");
        if (!param_value_matches(type == schema->end() ? Json() : *type, *value, *rendered,
                                 *decoded))
            return header_name + " header does not match the request body's " + argument +
                   " argument";
    }
    return std::nullopt;
}

} // namespace fastmcpp::mcp
