#include "fastmcpp/resources/template.hpp"

#include "fastmcpp/exceptions.hpp"

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>

namespace fastmcpp::resources
{

namespace
{
std::string to_lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Parameter names with hyphens are exposed to providers as underscore-keyed entries, so a
// template such as `data://{user-id}/{first-name}` produces params
// {"user_id": ..., "first_name": ...}.
std::string normalize_param_key(const std::string& name)
{
    std::string result;
    result.reserve(name.size());
    for (char c : name)
        result.push_back(c == '-' ? '_' : c);
    return result;
}

ParamKind kind_from_schema_type(const std::string& schema_type)
{
    if (schema_type == "boolean")
        return ParamKind::Boolean;
    if (schema_type == "integer")
        return ParamKind::Integer;
    if (schema_type == "number")
        return ParamKind::Number;
    return ParamKind::String;
}
} // namespace

Json coerce_param_value(const std::string& value, ParamKind kind, const std::string& param_name)
{
    switch (kind)
    {
    case ParamKind::String:
        return Json(value);
    case ParamKind::Boolean:
    {
        const std::string lower = to_lower(value);
        if (lower == "true" || lower == "1" || lower == "yes")
            return Json(true);
        if (lower == "false" || lower == "0" || lower == "no")
            return Json(false);
        throw fastmcpp::ValidationError("Invalid boolean value for " + param_name + ": '" + value +
                                        "'");
    }
    case ParamKind::Integer:
    {
        try
        {
            size_t consumed = 0;
            long long v = std::stoll(value, &consumed);
            if (consumed != value.size())
                throw fastmcpp::ValidationError("Invalid int value for " + param_name + ": '" +
                                                value + "'");
            return Json(v);
        }
        catch (const fastmcpp::ValidationError&)
        {
            throw;
        }
        catch (const std::exception&)
        {
            throw fastmcpp::ValidationError("Invalid int value for " + param_name + ": '" + value +
                                            "'");
        }
    }
    case ParamKind::Number:
    {
        try
        {
            size_t consumed = 0;
            double v = std::stod(value, &consumed);
            if (consumed != value.size())
                throw fastmcpp::ValidationError("Invalid float value for " + param_name + ": '" +
                                                value + "'");
            return Json(v);
        }
        catch (const fastmcpp::ValidationError&)
        {
            throw;
        }
        catch (const std::exception&)
        {
            throw fastmcpp::ValidationError("Invalid float value for " + param_name + ": '" +
                                            value + "'");
        }
    }
    }
    return Json(value);
}

// URL-decode a string (RFC 3986)
static std::string decode(const std::string& encoded, bool plus)
{
    std::string result;
    result.reserve(encoded.size());

    for (size_t i = 0; i < encoded.size(); ++i)
    {
        if (encoded[i] == '%' && i + 2 < encoded.size())
        {
            // Parse hex digits
            char hex[3] = {encoded[i + 1], encoded[i + 2], '\0'};
            char* end = nullptr;
            long value = std::strtol(hex, &end, 16);
            if (end == hex + 2 && std::isxdigit(static_cast<unsigned char>(hex[0])))
            {
                result += static_cast<char>(value);
                i += 2;
                continue;
            }
        }
        else if (plus && encoded[i] == '+')
        {
            result += ' ';
            continue;
        }
        result += encoded[i];
    }

    return result;
}

std::string url_decode(const std::string& encoded)
{
    return decode(encoded, true);
}

// URL-encode a string (RFC 3986)
std::string url_encode(const std::string& decoded)
{
    std::ostringstream encoded;
    encoded.fill('0');
    encoded << std::hex;

    for (unsigned char c : decoded)
    {
        // Keep alphanumeric and other accepted characters intact
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
        {
            encoded << c;
        }
        else
        {
            // Percent-encode
            encoded << '%' << std::uppercase << std::setw(2) << static_cast<int>(c);
        }
    }

    return encoded.str();
}

// Extract path parameters from URI template: {var}, {var*}
std::vector<std::string> extract_path_params(const std::string& uri_template)
{
    std::vector<std::string> params;
    // {?...} and {&...} are query blocks, not path parameters.
    std::regex path_param_regex(R"(\{([^?&}*][^}*]*)\*?\})");

    auto begin = std::sregex_iterator(uri_template.begin(), uri_template.end(), path_param_regex);
    auto end = std::sregex_iterator();

    for (auto it = begin; it != end; ++it)
        params.push_back((*it)[1].str());

    return params;
}

// Extract query parameters from URI template: {?a,b,c} and {&d}, any number of blocks
std::vector<std::string> extract_query_params(const std::string& uri_template)
{
    std::vector<std::string> params;
    std::regex query_param_regex(R"(\{[?&]([^}]+)\})");

    auto begin = std::sregex_iterator(uri_template.begin(), uri_template.end(), query_param_regex);
    auto end = std::sregex_iterator();

    for (auto it = begin; it != end; ++it)
    {
        std::smatch match = *it;
        std::string param_list = match[1].str();

        // Split by comma
        std::istringstream iss(param_list);
        std::string param;
        while (std::getline(iss, param, ','))
        {
            // Trim whitespace
            size_t start = param.find_first_not_of(" \t");
            size_t end_pos = param.find_last_not_of(" \t");
            if (start != std::string::npos)
            {
                auto name = param.substr(start, end_pos - start + 1);
                if (!name.empty() && name.back() == '*')
                    name.pop_back();
                if (!name.empty())
                    params.push_back(name);
            }
        }
    }

    return params;
}

// Escape special regex characters
static std::string escape_regex(const std::string& str)
{
    static const std::regex special_chars(R"([.^$|()[\]{}*+?\\])");
    return std::regex_replace(str, special_chars, R"(\$&)");
}

namespace
{
bool is_hex(char c)
{
    return std::isxdigit(static_cast<unsigned char>(c)) != 0;
}

// RFC 3986 unreserved + reserved characters stay as written in a literal.
bool literal_safe(unsigned char c)
{
    static const std::string reserved = ":/?#[]@!$&'()*+,;=";
    return std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' ||
           reserved.find(static_cast<char>(c)) != std::string::npos;
}

std::string hex_class(char c)
{
    const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const char lo = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (up == lo)
        return std::string(1, c);
    return std::string("[") + up + lo + "]";
}

// A literal run matches as written or percent-encoded (RFC 6570 section 3.1),
// with hex digits in either case; an existing %XX triplet matches case-insensitively.
std::string literal_pattern(const std::string& text)
{
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    for (size_t i = 0; i < text.size();)
    {
        if (text[i] == '%' && i + 2 < text.size() && is_hex(text[i + 1]) && is_hex(text[i + 2]))
        {
            out += "%" + hex_class(text[i + 1]) + hex_class(text[i + 2]);
            i += 3;
            continue;
        }
        // One UTF-8 character (all its bytes) as written or encoded.
        size_t len = 1;
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead >= 0xF0)
            len = 4;
        else if (lead >= 0xE0)
            len = 3;
        else if (lead >= 0xC0)
            len = 2;
        len = std::min(len, text.size() - i);
        const std::string ch = text.substr(i, len);
        if (len == 1 && literal_safe(lead))
        {
            out += escape_regex(ch);
        }
        else
        {
            std::string encoded;
            for (unsigned char b : ch)
                encoded +=
                    std::string("%") + hex_class(digits[b >> 4]) + hex_class(digits[b & 0xF]);
            out += "(?:" + escape_regex(ch) + "|" + encoded + ")";
        }
        i += len;
    }
    return out;
}
} // namespace

void validate_uri_template(const std::string& uri_template)
{
    static const std::regex level3(R"(\{([+#./;]))");
    std::set<std::string> ops;
    for (auto it = std::sregex_iterator(uri_template.begin(), uri_template.end(), level3);
         it != std::sregex_iterator(); ++it)
        ops.insert((*it)[1].str());
    if (!ops.empty())
    {
        std::string joined;
        for (const auto& op : ops)
            joined += (joined.empty() ? "" : ", ") + op;
        throw fastmcpp::ValidationError("RFC 6570 level-3 operators {" + joined +
                                        "...} are not supported. Use {?param} or {&param} for "
                                        "query parameters or {param} for path parameters.");
    }
    static const std::regex set_expansion(R"(\{([a-zA-Z_][\w-]*,[^}]+)\})");
    std::vector<std::string> sets;
    for (auto it = std::sregex_iterator(uri_template.begin(), uri_template.end(), set_expansion);
         it != std::sregex_iterator() && sets.size() < 2; ++it)
        sets.push_back("{" + (*it)[1].str() + "}");
    if (!sets.empty())
    {
        std::string examples = sets[0];
        if (sets.size() > 1)
            examples += ", " + sets[1];
        throw fastmcpp::ValidationError("Set expansion syntax like " + examples +
                                        " is not supported. Use {{?param1,param2}} for multiple "
                                        "query parameters.");
    }
}

// Build regex pattern from URI template
std::string build_regex_pattern(const std::string& uri_template)
{
    std::string pattern = uri_template;

    // First, escape special regex characters in the template (except our placeholders)
    // We'll do this by processing segment by segment

    std::string result;
    size_t pos = 0;
    bool saw_query_block = false;

    while (pos < pattern.size())
    {
        // Find next placeholder
        size_t placeholder_start = pattern.find('{', pos);

        if (placeholder_start == std::string::npos)
        {
            // No more placeholders, escape the rest
            result += literal_pattern(pattern.substr(pos));
            break;
        }

        // Escape literal text before placeholder
        if (placeholder_start > pos)
            result += literal_pattern(pattern.substr(pos, placeholder_start - pos));

        // Find end of placeholder
        size_t placeholder_end = pattern.find('}', placeholder_start);
        if (placeholder_end == std::string::npos)
        {
            // Malformed template, escape the rest
            result += escape_regex(pattern.substr(placeholder_start));
            break;
        }

        std::string placeholder =
            pattern.substr(placeholder_start, placeholder_end - placeholder_start + 1);

        // Check what kind of placeholder
        if (placeholder.rfind("{?", 0) == 0 || placeholder.rfind("{&", 0) == 0)
        {
            // Query block(s): one optional query string for all of them, so
            // `{?a}{&b}` (or two `{?}` blocks) still matches `?a=1&b=2`.
            if (!saw_query_block)
                result += R"((?:\?([^#]*))?)";
            saw_query_block = true;
        }
        else if (placeholder.back() == '*' || placeholder.find('*') != std::string::npos)
        {
            // Wildcard parameter {var*} - matches anything including slashes
            // Use simple capturing group (std::regex doesn't support named groups)
            result += "(.+)";
        }
        else
        {
            // Regular parameter {var} - matches anything except slashes
            // Use simple capturing group (std::regex doesn't support named groups)
            result += "([^/?#]+)";
        }

        pos = placeholder_end + 1;
    }

    return "^" + result + "$";
}

void ResourceTemplate::parse()
{
    validate_uri_template(uri_template);
    parsed_params.clear();

    // Extract path parameters
    for (const auto& name : extract_path_params(uri_template))
    {
        TemplateParameter param;
        param.name = name;

        // Check if wildcard
        std::string wildcard_pattern = "{" + name + "*}";
        param.is_wildcard = (uri_template.find(wildcard_pattern) != std::string::npos);
        param.is_query = false;

        parsed_params.push_back(param);
    }

    // Extract query parameters
    for (const auto& name : extract_query_params(uri_template))
    {
        TemplateParameter param;
        param.name = name;
        param.is_wildcard = uri_template.find("?" + name + "*") != std::string::npos ||
                            uri_template.find("&" + name + "*") != std::string::npos ||
                            uri_template.find("," + name + "*") != std::string::npos;
        param.is_query = true;

        parsed_params.push_back(param);
    }

    // Infer per-parameter kind from the JSON schema, if present.
    // Boolean/integer/number params go through typed coercion with ValidationError on
    // invalid literals.
    if (parameters.is_object() && parameters.contains("properties") &&
        parameters["properties"].is_object())
    {
        const auto& props = parameters["properties"];
        for (auto& param : parsed_params)
        {
            if (!props.contains(param.name))
                continue;
            const auto& prop = props[param.name];
            if (!prop.is_object())
                continue;

            if (param.is_query && prop.contains("type") && prop["type"] == "array")
            {
                param.is_list = true;
                if (prop.contains("items") && prop["items"].is_object() &&
                    prop["items"].contains("type") && prop["items"]["type"].is_string())
                    param.kind = kind_from_schema_type(prop["items"]["type"].get<std::string>());
            }
            else if (prop.contains("type") && prop["type"].is_string())
                param.kind = kind_from_schema_type(prop["type"].get<std::string>());
            else if (prop.contains("type") && prop["type"].is_array())
            {
                // JSON schema allows ["integer", "null"] etc. — pick the first
                // non-null type.
                for (const auto& t : prop["type"])
                {
                    if (!t.is_string())
                        continue;
                    std::string s = t.get<std::string>();
                    if (s == "null")
                        continue;
                    param.kind = kind_from_schema_type(s);
                    break;
                }
            }
        }
    }

    // Build and compile regex
    std::string pattern = build_regex_pattern(uri_template);

    try
    {
        uri_regex = std::regex(pattern, std::regex::ECMAScript);
    }
    catch (const std::regex_error& e)
    {
        throw fastmcpp::ValidationError("Failed to compile URI template regex: " +
                                        std::string(e.what()));
    }
}

namespace
{
using Params = std::unordered_map<std::string, std::string>;
constexpr auto none = std::string::npos;

std::string path_key(std::string key)
{
    for (char& c : key)
        if (!std::isalnum(static_cast<unsigned char>(c)))
            c = '_';
    if (key.empty() || std::isdigit(static_cast<unsigned char>(key.front())))
        key.insert(key.begin(), '_');
    return key;
}

std::string decode_path(std::string value)
{
    // Unlike form data a path keeps '+' as written.
    return decode(value, false);
}

std::string encode_literal(const std::string& text)
{
    std::string out;
    for (size_t i = 0; i < text.size(); ++i)
        if (text[i] == '%' && i + 2 < text.size() && is_hex(text[i + 1]) && is_hex(text[i + 2]))
        {
            out.append(text, i, 3);
            i += 2;
        }
        else if (literal_safe(static_cast<unsigned char>(text[i])))
            out += text[i];
        else
            out += url_encode(text.substr(i, 1));
    return out;
}

struct Token
{
    enum Kind
    {
        Literal,
        Variable,
        Continuation
    } kind;
    std::string text;
    std::string excluded;
    bool wildcard = false;
    bool query = false;
    std::vector<std::string> keys;
};

struct Program
{
    std::vector<Token> nodes;
    bool literal_query = false;
    bool shared = false;
    bool contended = false;
};

Program compile_path(const std::string& pattern)
{
    Program program;
    auto& nodes = program.nodes;
    size_t vars = 0;
    bool query = false;
    std::string preceding;
    bool after_variable = false;
    for (size_t pos = 0; pos < pattern.size();)
    {
        auto open = pattern.find('{', pos);
        auto close = open == none ? none : pattern.find('}', open);
        if (close == none)
            open = pattern.size();
        if (open > pos)
        {
            auto literal = pattern.substr(pos, open - pos);
            nodes.push_back({Token::Literal, literal});
            for (char c : literal)
            {
                if (c == '?')
                    program.literal_query = query = true;
                if (c == '#')
                    query = false;
                if (c == '/')
                    vars = 0;
            }
            if (after_variable)
                preceding = literal;
        }
        if (close == none)
            break;
        auto name = pattern.substr(open + 1, close - open - 1);
        pos = close + 1;
        if (name.empty())
            continue;
        if (name.front() == '?' || name.front() == '&')
        {
            if (query && name.front() == '&')
            {
                Token node{Token::Continuation, name};
                node.keys = extract_query_params("{" + name + "}");
                nodes.push_back(std::move(node));
            }
            continue;
        }
        bool wildcard = name.back() == '*';
        if (wildcard)
            name.pop_back();
        if (!query && ++vars > 1)
            program.shared = true;
        Token node{Token::Variable, path_key(name),
                   query      ? "&#"
                   : wildcard ? "\n"
                              : "/",
                   wildcard, query};
        if (!query && !wildcard && !preceding.empty())
        {
            unsigned char delimiter = preceding.back();
            if (delimiter < 128 && !std::isalnum(delimiter) && delimiter != '/' && delimiter != '%')
                node.excluded += static_cast<char>(delimiter);
        }
        preceding.clear();
        after_variable = true;
        nodes.push_back(std::move(node));
    }
    size_t next = none;
    for (size_t i = nodes.size(); i-- > 0;)
    {
        const auto& node = nodes[i];
        if (node.kind == Token::Literal)
            continue;
        if (next != none)
        {
            std::string separator;
            for (auto j = i + 1; j < next; ++j)
                separator += nodes[j].text;
            if (node.kind == Token::Continuation ||
                (separator.find_first_of(node.excluded) == none &&
                 !(next == nodes.size() - 1 &&
                   separator.find_first_of(nodes[next].excluded) != none)))
                program.contended = true;
        }
        next = i;
    }
    return program;
}

// A literal may arrive as UTF-8 or percent-encoded. Existing percent triplets
// retain their identity, including when the caller changes the hex case.
size_t literal_end(const std::string& text, size_t pos, const std::string& literal)
{
    for (size_t i = 0; i < literal.size(); ++i)
    {
        if (pos == text.size())
            return none;
        unsigned char c = literal[i];
        if (c == '%' && i + 2 < literal.size() && is_hex(literal[i + 1]) && is_hex(literal[i + 2]))
        {
            if (text[pos] != '%' || pos + 2 >= text.size() ||
                to_lower(text.substr(pos + 1, 2)) != to_lower(literal.substr(i + 1, 2)))
                return none;
            i += 2;
            pos += 3;
        }
        else if (c == static_cast<unsigned char>(text[pos]))
            ++pos;
        else if (!literal_safe(c) && text[pos] == '%' && pos + 2 < text.size() &&
                 is_hex(text[pos + 1]) && is_hex(text[pos + 2]) &&
                 url_decode(text.substr(pos, 3))[0] == literal[i])
            pos += 3;
        else
            return none;
    }
    return pos;
}

struct PathMatch
{
    Params params;
    std::string query;
    std::string forwarded;
};

size_t continuation_value(const Token& node, const std::string& text, size_t pos)
{
    if (pos == text.size() || text[pos] != '&')
        return none;
    for (const auto& key : node.keys)
    {
        auto end = pos + 1 + key.size();
        if (end < text.size() && text[end] == '=' && text.compare(pos + 1, key.size(), key) == 0)
            return end + 1;
        auto encoded = url_encode(key);
        end = pos + 1 + encoded.size();
        if (encoded != key && end < text.size() && text[end] == '=' &&
            to_lower(text.substr(pos + 1, encoded.size())) == to_lower(encoded))
            return end + 1;
    }
    return none;
}

std::optional<PathMatch> match_path(const std::string& pattern, const std::string& incoming)
{
    const auto program = compile_path(pattern);
    const auto& nodes = program.nodes;
    std::string text = incoming.substr(0, pattern.find('#') == none ? incoming.find('#') : none);
    const auto q = text.find('?');
    PathMatch result;
    if (!program.literal_query && q != none)
    {
        result.query = text.substr(q + 1);
        text.resize(q);
    }
    if (program.shared)
    {
        size_t length = 0;
        for (unsigned char c : text)
        {
            if (c == '?')
                break;
            if (c == '/')
                length = 0;
            else if ((c & 0xc0) != 0x80 && ++length > 256)
                return std::nullopt;
        }
    }

    // Work backwards. For each token and input position record the greediest
    // end that leaves a viable suffix. A repeated name can invalidate a split
    // later, so bound retries separately from this linear pass.
    const auto n = text.size();
    const auto m = nodes.size();
    if ((program.contended && n > 65536) || (m + 1) > 8388608 / (n + 1))
        return std::nullopt;
    using Row = std::vector<size_t>;
    std::vector<Row> best(m + 1, Row(n + 1, none));
    best[m][n] = n;
    for (size_t j = m; j-- > 0;)
    {
        const auto& node = nodes[j];
        auto& row = best[j];
        auto& after = best[j + 1];
        size_t stop = none;
        for (size_t i = n + 1; i-- > 0;)
        {
            if (node.kind == Token::Literal)
            {
                auto end = literal_end(text, i, node.text);
                if (end != none && after[end] != none)
                    row[i] = end;
            }
            else if (node.kind == Token::Variable)
            {
                if (i < n && node.excluded.find(text[i]) != none)
                    stop = none;
                if (stop != none)
                    row[i] = stop;
                if (stop == none && after[i] != none)
                {
                    stop = i;
                    if (node.query)
                        row[i] = i;
                }
            }
            else
            {
                if (after[i] != none)
                    row[i] = i;
                auto start = continuation_value(node, text, i);
                if (start != none)
                {
                    auto end = text.find_first_of("&#", start);
                    if (end == none)
                        end = n;
                    while (end > start && row[end] == none)
                        --end;
                    if (row[end] != none)
                        row[i] = end;
                }
            }
        }
    }
    if (best[0][0] == none)
        return std::nullopt;

    struct Step
    {
        size_t j, begin, end;
    };
    std::vector<Step> path;
    std::unordered_map<std::string, size_t> first;
    size_t budget = std::max<size_t>(20000, 64 + 4 * m + n);
    size_t j = 0, pos = 0;
    while (j < m)
    {
        if (budget-- == 0)
            return std::nullopt;
        const auto& node = nodes[j];
        auto end = best[j][pos];
        bool allowed = true;
        if (node.kind == Token::Variable)
        {
            auto [it, inserted] = first.emplace(node.text, path.size());
            if (!inserted)
            {
                const auto& earlier = path[it->second];
                const auto size = earlier.end - earlier.begin;
                if (nodes[earlier.j].wildcard == node.wildcard)
                {
                    end = pos + size;
                    allowed = end <= n && best[j + 1][end] != none &&
                              text.compare(pos, size, text, earlier.begin, size) == 0;
                }
                else
                    allowed = decode_path(text.substr(earlier.begin, size)) ==
                              decode_path(text.substr(pos, end - pos));
                budget -= std::min(budget, size / 4096);
            }
        }
        if (!allowed)
        {
            bool found = false;
            while (!path.empty())
            {
                auto& step = path.back();
                const auto& prev = nodes[step.j];
                if (prev.kind == Token::Variable && first.at(prev.text) == path.size() - 1)
                {
                    const auto min_end = step.begin + (prev.query ? 0 : 1);
                    while (step.end > min_end)
                    {
                        if (budget-- == 0)
                            return std::nullopt;
                        if (best[step.j + 1][--step.end] != none)
                        {
                            j = step.j + 1;
                            pos = step.end;
                            found = true;
                            break;
                        }
                    }
                    if (found)
                        break;
                    first.erase(prev.text);
                }
                path.pop_back();
            }
            if (!found)
                return std::nullopt;
            continue;
        }
        path.push_back({j, pos, end});
        if (node.kind != Token::Continuation || end == pos)
            ++j;
        pos = end;
    }
    for (auto& step : path)
    {
        const auto& node = nodes[step.j];
        if (node.kind == Token::Literal)
            result.forwarded += encode_literal(node.text);
        else if (node.kind == Token::Continuation)
        {
            auto raw = text.substr(step.begin, step.end - step.begin);
            result.query += raw;
            result.forwarded += raw;
        }
        else
        {
            auto value = decode_path(text.substr(step.begin, step.end - step.begin));
            result.params[node.text] = value;
            if (!node.wildcard)
                result.forwarded += url_encode(value);
            else
            {
                size_t start = 0;
                for (size_t slash; (slash = value.find('/', start)) != none; start = slash + 1)
                    result.forwarded += url_encode(value.substr(start, slash - start)) + "/";
                result.forwarded += url_encode(value.substr(start));
            }
        }
    }
    if (!program.literal_query && !result.query.empty())
        result.forwarded += "?" + result.query;
    return result;
}

using Query = std::unordered_map<std::string, std::vector<std::string>>;
Query parse_query(const std::string& query)
{
    Query result;
    std::istringstream stream(query);
    std::string pair;
    while (std::getline(stream, pair, '&'))
    {
        auto eq = pair.find('=');
        if (!pair.empty())
            result[url_decode(pair.substr(0, eq))].push_back(eq == none ? "" : pair.substr(eq + 1));
    }
    return result;
}
} // namespace

std::optional<Params> ResourceTemplate::match(const std::string& uri) const
{
    auto path = match_path(uri_template, uri);
    if (!path)
        return std::nullopt;
    auto query = parse_query(path->query);
    for (const auto& param : parsed_params)
        if (param.is_query && query.count(param.name))
            path->params.emplace(normalize_param_key(param.name),
                                 url_decode(query.at(param.name).front()));
    return std::move(path->params);
}

std::optional<std::string> ResourceTemplate::forward_uri(const std::string& uri) const
{
    auto path = match_path(uri_template, uri);
    if (!path)
        return std::nullopt;
    return std::move(path->forwarded);
}

Json ResourceTemplate::build_typed_params(const Params& raw, const std::string& uri) const
{
    Json result = Json::object();
    std::set<std::string> path_keys;
    for (const auto& p : parsed_params)
        if (!p.is_query)
            path_keys.insert(path_key(p.name));
    std::optional<Query> query;
    for (const auto& p : parsed_params)
    {
        auto key = p.is_query ? normalize_param_key(p.name) : path_key(p.name);
        if (!raw.count(key) || (p.is_query && path_keys.count(key)))
            continue;
        if (p.is_query && (p.is_wildcard || p.is_list) && !uri.empty())
        {
            if (!query)
            {
                auto match = match_path(uri_template, uri);
                query = match ? parse_query(match->query) : Query{};
            }
            auto& values = (*query)[p.name];
            auto& list = result[key] = Json::array();
            if (p.is_wildcard)
                for (auto& value : values)
                    list.push_back(coerce_param_value(url_decode(value), p.kind, key));
            else if (!values.empty() && !values.front().empty())
            {
                const auto& value = values.front();
                size_t start = 0;
                for (;;)
                {
                    auto end = value.find(',', start);
                    list.push_back(coerce_param_value(url_decode(value.substr(start, end - start)),
                                                      p.kind, key));
                    if (end == none)
                        break;
                    start = end + 1;
                }
            }
        }
        else
            result[key] = coerce_param_value(raw.at(key), p.kind, key);
    }
    for (const auto& [key, value] : raw)
        if (!result.contains(key))
            result[key] = value;
    return result;
}

void ResourceTemplate::enforce_security(const Params& raw, const std::string& uri,
                                        const std::optional<ResourceSecurity>& server_default) const
{
    enforce_resource_security(security, raw, uri, server_default);
    if (proxy)
    {
        auto q = uri.find('?');
        if (q == none)
            return;
        for (const auto& [name, values] : parse_query(uri.substr(q + 1, uri.find('#') - q - 1)))
            for (const auto& key : {normalize_param_key(name), path_key(name)})
                if (raw.count(key))
                    for (auto& value : values)
                    {
                        enforce_resource_security(security, {{key, url_decode(value)}}, uri,
                                                  server_default);
                        std::istringstream parts(value);
                        std::string part;
                        while (std::getline(parts, part, ','))
                            enforce_resource_security(security, {{key, url_decode(part)}}, uri,
                                                      server_default);
                    }
    }
    else if (std::any_of(parsed_params.begin(), parsed_params.end(),
                         [](const auto& p) { return p.is_query && (p.is_list || p.is_wildcard); }))
    {
        auto typed = build_typed_params(raw, uri);
        for (auto& [key, value] : typed.items())
            if (value.is_array())
                for (auto& item : value)
                    if (item.is_string())
                        enforce_resource_security(security, {{key, item.get<std::string>()}}, uri,
                                                  server_default);
    }
}

void ResourceTemplate::bind_proxy_uri(const std::string& uri)
{
    auto forwarded = forward_uri(uri);
    if (!forwarded || !provider)
        return;
    provider = [inner = provider, target = *forwarded](const Json& params)
    {
        Json with_uri = params.is_object() ? params : Json::object();
        with_uri["uri"] = target;
        return inner(with_uri);
    };
}

Resource
ResourceTemplate::create_resource(const std::string& uri,
                                  const std::unordered_map<std::string, std::string>& params) const
{
    Resource resource;
    resource.uri = uri;
    resource.name = name;
    resource.description = description;
    resource.mime_type = mime_type;
    resource.app = app;

    // Preserve template-level
    // metadata so resources instantiated from a template carry the template's
    // display annotations rather than appearing unstyled/unannotated.
    resource.title = title;
    resource.annotations = annotations;
    resource.icons = icons;
    resource.version = version;
    resource.available_versions = available_versions;
    resource.tags = tags;
    resource.auth = auth;
    resource.task_support = task_support;

    // Create a provider that captures the extracted params and delegates to the template provider
    if (provider)
    {
        // Capture params by value for the lambda
        auto captured_params = params;
        auto template_provider = provider;

        resource.provider = [captured_params,
                             template_provider](const Json& extra_params) -> ResourceContent
        {
            // Merge captured params with any extra params
            Json merged_params = Json::object();
            for (const auto& [key, value] : captured_params)
                merged_params[key] = value;
            for (const auto& [key, value] : extra_params.items())
                merged_params[key] = value;
            return template_provider(merged_params);
        };
    }

    return resource;
}

} // namespace fastmcpp::resources
