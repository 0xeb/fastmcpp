#include "fastmcpp/util/json_schema_type.hpp"

#include "fastmcpp/util/json.hpp"
#include "fastmcpp/util/linear_regex.hpp"

#include <cmath>
#include <list>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fastmcpp::util::schema_type
{
namespace
{

bool is_number(const std::string& s, double& out)
{
    try
    {
        size_t idx = 0;
        out = std::stod(s, &idx);
        return idx == s.size();
    }
    catch (...)
    {
        return false;
    }
}

std::unordered_map<std::string, std::regex>& regex_cache()
{
    static std::unordered_map<std::string, std::regex> cache;
    return cache;
}

std::mutex& regex_cache_mutex()
{
    static std::mutex m;
    return m;
}

// Only for the built-in format patterns below (a fixed set of keys, so the cache stays small).
const std::regex* cached_regex(const std::string& key, const std::string& pattern) noexcept
{
    std::lock_guard<std::mutex> lock(regex_cache_mutex());
    auto& cache = regex_cache();
    auto it = cache.find(key);
    if (it != cache.end())
        return &it->second;
    // Silently drop unsupported regex patterns
    // (lookahead, certain Unicode escapes) so real-world OpenAPI specs (AWS, Azure) do
    // not crash json_schema_to_value. Return nullptr — callers must treat as "no
    // pattern constraint".
    try
    {
        auto [ins_it, _] = cache.emplace(key, std::regex(pattern));
        return &ins_it->second;
    }
    catch (const std::regex_error&)
    {
        return nullptr;
    }
}

// Backward-compatible reference overload for built-in patterns guaranteed to compile.
const std::regex& cached_regex_required(const std::string& key, const std::string& pattern)
{
    auto* p = cached_regex(key, pattern);
    if (!p)
        throw fastmcpp::ValidationError("internal regex compile failure for built-in pattern: " +
                                        key);
    return *p;
}

// ---- Conversion limits (bounded caches, nesting and work limits) ----
constexpr int kMaxConversionDepth = 64;
constexpr int kMaxNesting = 4 * kMaxConversionDepth;
constexpr size_t kMaxConversionSteps = 50000;
constexpr size_t kMaxCachedPatterns = 256;

struct ConversionState
{
    const Json* root = nullptr;
    int depth = 0;
    size_t steps = 0;
};

thread_local ConversionState* g_conversion = nullptr;

// Raise if dicts and lists nest too deeply, without recursing (so a schema or value deep
// enough to overflow the stack fails cleanly).
void check_nesting(const fastmcpp::Json& root, const char* what)
{
    std::vector<std::pair<const fastmcpp::Json*, int>> stack{{&root, 0}};
    while (!stack.empty())
    {
        auto [node, depth] = stack.back();
        stack.pop_back();
        if (depth > kMaxNesting)
            throw fastmcpp::ValidationError(std::string(what) + " is too deeply nested to convert");
        if (node->is_object() || node->is_array())
            for (const auto& child : *node)
                stack.emplace_back(&child, depth + 1);
    }
}

struct DepthGuard
{
    explicit DepthGuard(const std::string& path)
    {
        auto& c = *g_conversion;
        if (c.depth >= kMaxConversionDepth)
            throw fastmcpp::ValidationError("JSON schema is too deeply nested to convert at " +
                                            path);
        if (++c.steps > kMaxConversionSteps)
            throw fastmcpp::ValidationError("JSON schema is too large to convert");
        ++c.depth;
    }
    ~DepthGuard()
    {
        --g_conversion->depth;
    }
    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;
};

// User `pattern` keywords: Rust-syntax, linear-time, unanchored search like Pydantic's
// rust-regex engine. Compiled patterns live in a bounded LRU cache shared across threads.
// A pattern that does not compile (look-around, unsupported escapes) is cached as nullptr,
// meaning "no constraint".
class PatternCache
{
  public:
    std::shared_ptr<const fastmcpp::util::LinearRegex> get(const std::string& pattern)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = index_.find(pattern);
        if (it != index_.end())
        {
            order_.splice(order_.begin(), order_, it->second);
            return it->second->second;
        }
        std::shared_ptr<const fastmcpp::util::LinearRegex> compiled;
        try
        {
            compiled = std::make_shared<const fastmcpp::util::LinearRegex>(
                fastmcpp::util::LinearRegex::compile(pattern));
        }
        catch (const fastmcpp::util::LinearRegex::Error&)
        {
            compiled = nullptr;
        }
        order_.emplace_front(pattern, compiled);
        index_[pattern] = order_.begin();
        if (order_.size() > kMaxCachedPatterns)
        {
            index_.erase(order_.back().first);
            order_.pop_back();
        }
        return compiled;
    }

  private:
    using Entry = std::pair<std::string, std::shared_ptr<const fastmcpp::util::LinearRegex>>;
    std::mutex mutex_;
    std::list<Entry> order_;
    std::unordered_map<std::string, std::list<Entry>::iterator> index_;
};

PatternCache& pattern_cache()
{
    static PatternCache cache;
    return cache;
}

SchemaValue convert(const fastmcpp::Json& schema, const fastmcpp::Json& instance,
                    const std::string& path);

void enforce_enum_const(const fastmcpp::Json& schema, const fastmcpp::Json& instance,
                        const std::string& path)
{
    if (schema.contains("const"))
    {
        if (schema["const"] != instance)
            throw fastmcpp::ValidationError("Const mismatch at " + path);
    }
    if (schema.contains("enum"))
    {
        // Empty enum still rejects gracefully.
        if (!schema["enum"].is_array())
            throw fastmcpp::ValidationError("Enum schema must be an array at " + path);
        bool ok = false;
        for (const auto& v : schema["enum"])
        {
            if (v == instance)
            {
                ok = true;
                break;
            }
        }
        if (!ok)
            throw fastmcpp::ValidationError("Enum mismatch at " + path);
    }
}

SchemaValue handle_string(const fastmcpp::Json& schema, const fastmcpp::Json& instance,
                          const std::string& path)
{
    std::string value;
    if (instance.is_string())
        value = instance.get<std::string>();
    else if (instance.is_number() || instance.is_boolean() || instance.is_null())
        value = instance.dump();
    else
        throw fastmcpp::ValidationError("Expected string at " + path);

    if (schema.contains("format") && schema["format"].is_string())
    {
        auto fmt = schema["format"].get<std::string>();
        if (fmt == "json")
        {
            // Parse JSON-formatted strings into Json type
            try
            {
                return fastmcpp::util::json::parse(value);
            }
            catch (...)
            {
                throw fastmcpp::ValidationError("Invalid json format at " + path);
            }
        }
        else if (fmt == "email")
        {
            const auto& email_re = cached_regex_required("email", R"(^[^@\s]+@[^@\s]+\.[^@\s]+$)");
            if (!std::regex_match(value, email_re))
                throw fastmcpp::ValidationError("Invalid email format at " + path);
        }
        else if (fmt == "uri" || fmt == "uri-reference")
        {
            const auto& uri_re = cached_regex_required("uri", R"(^[a-zA-Z][a-zA-Z0-9+.-]*://.+)");
            if (fmt == "uri" && !std::regex_match(value, uri_re))
                throw fastmcpp::ValidationError("Invalid uri format at " + path);
            // uri-reference may be relative; allow any non-empty string
        }
        else if (fmt == "date-time")
        {
            const auto& dt_re = cached_regex_required(
                "date-time", R"(^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?Z$)");
            if (!std::regex_match(value, dt_re))
                throw fastmcpp::ValidationError("Invalid date-time format at " + path);
        }
    }
    if (schema.contains("minLength") && value.size() < schema["minLength"].get<size_t>())
        throw fastmcpp::ValidationError("minLength violation at " + path);
    if (schema.contains("maxLength") && value.size() > schema["maxLength"].get<size_t>())
        throw fastmcpp::ValidationError("maxLength violation at " + path);
    if (schema.contains("pattern") && schema["pattern"].is_string())
    {
        // If the pattern fails to compile (lookahead,
        // unsupported Unicode escapes, etc.), gracefully drop the constraint instead of crashing.
        // JSON Schema `pattern` is unanchored (ECMA-262 search), as in Pydantic's rust-regex.
        const auto pat = pattern_cache().get(schema["pattern"].get<std::string>());
        if (pat && !pat->search(value))
            throw fastmcpp::ValidationError("pattern violation at " + path);
    }
    return value;
}

SchemaValue handle_number(const fastmcpp::Json& schema, const fastmcpp::Json& instance,
                          const std::string& path, bool integer)
{
    double num = 0.0;
    if (instance.is_number())
    {
        num = instance.get<double>();
    }
    else if (instance.is_string())
    {
        if (!is_number(instance.get<std::string>(), num))
            throw fastmcpp::ValidationError("Expected numeric string at " + path);
    }
    else
    {
        throw fastmcpp::ValidationError("Expected number at " + path);
    }

    enforce_enum_const(schema, instance, path);

    // Draft 4 spells exclusivity as a boolean that tightens its sibling bound;
    // later drafts as a number of its own.
    const bool draft4_min_exclusive = schema.contains("exclusiveMinimum") &&
                                      schema["exclusiveMinimum"].is_boolean() &&
                                      schema["exclusiveMinimum"].get<bool>();
    const bool draft4_max_exclusive = schema.contains("exclusiveMaximum") &&
                                      schema["exclusiveMaximum"].is_boolean() &&
                                      schema["exclusiveMaximum"].get<bool>();
    if (schema.contains("minimum") && schema["minimum"].is_number())
    {
        double minv = schema["minimum"].get<double>();
        if (draft4_min_exclusive ? !(num > minv) : num < minv)
            throw fastmcpp::ValidationError(
                std::string(draft4_min_exclusive ? "Value not greater than exclusiveMinimum at "
                                                 : "Value below minimum at ") +
                path);
    }
    if (schema.contains("maximum") && schema["maximum"].is_number())
    {
        double maxv = schema["maximum"].get<double>();
        if (draft4_max_exclusive ? !(num < maxv) : num > maxv)
            throw fastmcpp::ValidationError(
                std::string(draft4_max_exclusive ? "Value not less than exclusiveMaximum at "
                                                 : "Value above maximum at ") +
                path);
    }
    if (schema.contains("exclusiveMinimum") && schema["exclusiveMinimum"].is_number())
    {
        double minv = schema["exclusiveMinimum"].get<double>();
        if (!(num > minv))
            throw fastmcpp::ValidationError("Value not greater than exclusiveMinimum at " + path);
    }
    if (schema.contains("exclusiveMaximum") && schema["exclusiveMaximum"].is_number())
    {
        double maxv = schema["exclusiveMaximum"].get<double>();
        if (!(num < maxv))
            throw fastmcpp::ValidationError("Value not less than exclusiveMaximum at " + path);
    }
    if (schema.contains("multipleOf"))
    {
        double step = schema["multipleOf"].get<double>();
        if (step != 0.0)
        {
            double div = num / step;
            double nearest = std::round(div);
            if (std::fabs(div - nearest) > 1e-9)
                throw fastmcpp::ValidationError("Value not multipleOf at " + path);
        }
    }

    if (integer)
        return static_cast<int64_t>(std::llround(num));
    return num;
}

SchemaValue handle_array(const fastmcpp::Json& schema, const fastmcpp::Json& instance,
                         const std::string& path)
{
    if (!instance.is_array())
        throw fastmcpp::ValidationError("Expected array at " + path);
    SchemaValue::array_t out;
    if (schema.contains("minItems") && instance.size() < schema["minItems"].get<size_t>())
        throw fastmcpp::ValidationError("minItems violation at " + path);
    if (schema.contains("maxItems") && instance.size() > schema["maxItems"].get<size_t>())
        throw fastmcpp::ValidationError("maxItems violation at " + path);
    if (schema.contains("items"))
    {
        const auto& items = schema["items"];
        if (items.is_array())
        {
            // Tuple validation
            for (size_t i = 0; i < instance.size(); ++i)
            {
                auto idx_path = path + "/" + std::to_string(i);
                const auto& item_schema = i < items.size() ? items[i] : fastmcpp::Json::object();
                out.push_back(convert(item_schema, instance[i], idx_path));
            }
            // additionalItems false handling
            bool allow_additional = true;
            if (schema.contains("additionalItems") && schema["additionalItems"].is_boolean())
                allow_additional = schema["additionalItems"].get<bool>();
            if (!allow_additional && instance.size() > items.size())
                throw fastmcpp::ValidationError("Too many items at " + path);
        }
        else
        {
            for (size_t i = 0; i < instance.size(); ++i)
            {
                auto idx_path = path + "/" + std::to_string(i);
                out.push_back(convert(items, instance[i], idx_path));
            }
        }
    }
    else
    {
        for (size_t i = 0; i < instance.size(); ++i)
        {
            out.push_back(
                convert(fastmcpp::Json::object(), instance[i], path + "/" + std::to_string(i)));
        }
    }
    if (schema.value("uniqueItems", false))
    {
        for (size_t i = 0; i < out.size(); ++i)
        {
            for (size_t j = i + 1; j < out.size(); ++j)
                if (schema_value_to_json(out[i]) == schema_value_to_json(out[j]))
                    throw fastmcpp::ValidationError("uniqueItems violation at " + path);
        }
    }
    return out;
}

SchemaValue handle_object(const fastmcpp::Json& schema, const fastmcpp::Json& instance,
                          const std::string& path)
{
    if (!instance.is_object())
        throw fastmcpp::ValidationError("Expected object at " + path);

    SchemaValue::object_t out;
    auto required = std::vector<std::string>{};
    if (schema.contains("required") && schema["required"].is_array())
        for (const auto& r : schema["required"])
            required.push_back(r.get<std::string>());

    // Properties
    if (schema.contains("properties") && schema["properties"].is_object())
    {
        for (const auto& [key, subschema] : schema["properties"].items())
        {
            std::string sub_path = path + "/" + key;
            if (instance.contains(key))
            {
                out[key] = convert(subschema, instance[key], sub_path);
            }
            else if (subschema.contains("default"))
            {
                // A declared default that does not validate is kept as declared.
                try
                {
                    out[key] = convert(subschema, subschema["default"], sub_path);
                }
                catch (const fastmcpp::ValidationError&)
                {
                    out[key] = subschema["default"];
                }
            }
            else if (std::find(required.begin(), required.end(), key) != required.end())
            {
                throw fastmcpp::ValidationError("Missing required property: " + key + " at " +
                                                path);
            }
        }
    }

    // Additional properties
    bool allow_additional = true;
    fastmcpp::Json additional_schema = fastmcpp::Json::object();
    if (schema.contains("additionalProperties"))
    {
        if (schema["additionalProperties"].is_boolean())
            allow_additional = schema["additionalProperties"].get<bool>();
        else
            additional_schema = schema["additionalProperties"];
    }

    for (const auto& [key, value] : instance.items())
    {
        if (schema.contains("properties") && schema["properties"].contains(key))
            continue;
        if (!allow_additional && additional_schema.empty())
            throw fastmcpp::ValidationError("Unexpected property: " + key + " at " + path);
        auto sub_path = path + "/" + key;
        if (!additional_schema.empty())
            out[key] = convert(additional_schema, value, sub_path);
        else
            out[key] = convert(fastmcpp::Json::object(), value, sub_path);
    }

    return out;
}

const Json& resolve_reference(const std::string& ref)
{
    if (ref == "#")
        return *g_conversion->root;
    if (ref.rfind("#/", 0) == 0)
    {
        try
        {
            return g_conversion->root->at(Json::json_pointer(ref.substr(1)));
        }
        catch (const Json::exception&)
        {
        }
    }
    throw ValidationError("Unresolved schema reference: " + ref);
}

bool annotation(const std::string& key)
{
    return key == "title" || key == "description" || key == "default" || key == "examples" ||
           key == "$defs" || key == "definitions" || key == "$schema" || key == "$id" ||
           key == "$comment" || key == "deprecated" || key == "readOnly" || key == "writeOnly" ||
           key == "discriminator";
}

// Merge object declarations before conversion so each member sees the fields
// and required names contributed by the others.
Json merge_objects(const Json& parent, const Json& members)
{
    Json merged = {{"type", "object"}, {"properties", Json::object()}};
    bool object = false;
    std::vector<const Json*> pending{&parent};
    std::unordered_set<const Json*> seen;
    for (const auto& member : members)
        pending.push_back(&member);
    while (!pending.empty())
    {
        const Json& current = *pending.back();
        pending.pop_back();
        if (!seen.insert(&current).second || current == true)
            continue;
        if (current == false)
            return false;
        if (!current.is_object())
            return parent;
        for (const auto& [key, value] : current.items())
        {
            if (annotation(key))
                continue;
            if (key == "$ref" && value.is_string())
                pending.push_back(&resolve_reference(value.get<std::string>()));
            else if (key == "allOf" && value.is_array())
                for (const auto& sub : value)
                    pending.push_back(&sub);
            else if (key == "type" && value == "object")
                object = true;
            else if (key == "properties" && value.is_object())
            {
                auto& props = merged["properties"];
                for (const auto& [name, prop] : value.items())
                {
                    if (!props.contains(name))
                        props[name] = prop;
                    else if (props[name] != prop)
                    {
                        auto& prior = props[name];
                        if (prior.size() == 1 && prior.contains("allOf") &&
                            prior["allOf"].is_array())
                            prior["allOf"].push_back(prop);
                        else
                            prior = Json{{"allOf", Json::array({prior, prop})}};
                    }
                }
            }
            else if (key == "required" && value.is_array())
            {
                for (const auto& name : value)
                    merged["required"].push_back(name);
            }
            else if (key == "additionalProperties" &&
                     (value.is_boolean() || value == Json::object()))
            {
                if (value == false)
                    merged[key] = false;
            }
            else
                return parent;
        }
    }
    return object ? merged : parent;
}

SchemaValue convert(const fastmcpp::Json& schema, const fastmcpp::Json& instance,
                    const std::string& path)
{
    DepthGuard guard(path);
    // JSON Schema permits boolean schemas: `true` accepts any value; `false` rejects all.
    // These must not crash json_schema_to_value when they appear as a property schema or
    // root schema.
    if (schema.is_boolean())
    {
        if (schema.get<bool>())
            return instance; // true: accept-any, pass through
        throw fastmcpp::ValidationError("schema=false rejects all values at " + path);
    }

    if (schema.contains("$ref") && schema["$ref"].is_string())
    {
        const auto& target = resolve_reference(schema["$ref"].get<std::string>());
        if (&target == &schema)
            return instance;
        return convert(target, instance, path);
    }

    for (const auto* keyword : {"anyOf", "oneOf"})
    {
        if (!schema.contains(keyword) || !schema[keyword].is_array())
            continue;
        Json parent = schema;
        parent.erase(keyword);
        if (parent.contains("properties") && !parent.contains("type"))
            parent["type"] = "object";
        bool constrained = false;
        for (auto it = parent.begin(); it != parent.end(); ++it)
            if (!annotation(it.key()) && it.key() != "type")
                constrained = true;
        std::string last_error;
        for (const auto& branch : schema[keyword])
        {
            try
            {
                if (!constrained)
                    return convert(branch, instance, path);
                Json combined = parent;
                combined["allOf"].push_back(branch);
                return convert(combined, instance, path);
            }
            catch (const ValidationError& e)
            {
                last_error = e.what();
                if (g_conversion->steps >= kMaxConversionSteps)
                    throw;
            }
        }
        throw ValidationError("No union branch matched at " + path + ": " + last_error);
    }
    if (schema.contains("allOf"))
    {
        Json parent = schema;
        parent.erase("allOf");
        const auto& members = schema["allOf"];
        if (!members.is_array())
            return convert(parent, instance, path);
        const Json* single = nullptr;
        bool simple = true;
        for (auto it = parent.begin(); it != parent.end(); ++it)
            if (!annotation(it.key()) && !(it.key() == "type" && *it == "object"))
                simple = false;
        for (const auto& member : members)
        {
            if (member == false)
                throw ValidationError("Unsatisfiable allOf at " + path);
            if (member == true || member == Json::object())
                continue;
            if (single)
                simple = false;
            single = &member;
        }
        if (simple && single && (!single->contains("properties") || single->contains("type")))
            return convert(*single, instance, path);
        return convert(merge_objects(parent, members), instance, path);
    }
    if (schema.contains("type") && schema["type"].is_array())
    {
        Json branch = schema;
        std::string last_error;
        for (const auto& t : schema["type"])
        {
            if (!t.is_string())
                continue;
            branch["type"] = t;
            try
            {
                return convert(branch, instance, path);
            }
            catch (const ValidationError& e)
            {
                last_error = e.what();
            }
        }
        throw ValidationError("No union branch matched at " + path + ": " + last_error);
    }

    // Enum/const pre-check
    enforce_enum_const(schema, instance, path);

    // Type dispatch
    if (schema.contains("type") && schema["type"].is_string())
    {
        auto type = schema["type"].get<std::string>();
        if (type == "null")
        {
            if (!instance.is_null())
                throw fastmcpp::ValidationError("Expected null at " + path);
            return nullptr;
        }
        if (type == "boolean")
        {
            if (instance.is_boolean())
                return instance.get<bool>();
            if (instance.is_string())
                return instance.get<std::string>() == "true";
            throw fastmcpp::ValidationError("Expected boolean at " + path);
        }
        if (type == "integer")
            return handle_number(schema, instance, path, true);
        if (type == "number")
            return handle_number(schema, instance, path, false);
        if (type == "string")
            return handle_string(schema, instance, path);
        if (type == "array")
            return handle_array(schema, instance, path);
        if (type == "object")
            return handle_object(schema, instance, path);
    }

    if (!schema.contains("type") && schema.contains("properties"))
        return handle_object(schema, instance, path);

    // Fallback: if schema is empty or untyped, return as-is Json
    return instance;
}

} // namespace

SchemaValue json_schema_to_value(const fastmcpp::Json& schema, const fastmcpp::Json& instance)
{
    check_nesting(schema, "JSON schema");
    check_nesting(instance, "Value");
    ConversionState state;
    state.root = &schema;
    ConversionState* const outer = g_conversion;
    g_conversion = &state;
    struct Restore
    {
        ConversionState* outer;
        ~Restore()
        {
            g_conversion = outer;
        }
    } restore{outer};
    return convert(schema, instance, "$");
}

fastmcpp::Json schema_value_to_json(const SchemaValue& value)
{
    struct Visitor
    {
        fastmcpp::Json operator()(std::nullptr_t) const
        {
            return nullptr;
        }
        fastmcpp::Json operator()(bool b) const
        {
            return b;
        }
        fastmcpp::Json operator()(int64_t i) const
        {
            return i;
        }
        fastmcpp::Json operator()(double d) const
        {
            return d;
        }
        fastmcpp::Json operator()(const std::string& s) const
        {
            return s;
        }
        fastmcpp::Json operator()(const std::vector<SchemaValue>& arr) const
        {
            fastmcpp::Json j = fastmcpp::Json::array();
            for (const auto& v : arr)
                j.push_back(schema_value_to_json(v));
            return j;
        }
        fastmcpp::Json operator()(const std::map<std::string, SchemaValue>& obj) const
        {
            fastmcpp::Json j = fastmcpp::Json::object();
            for (const auto& [k, v] : obj)
                j[k] = schema_value_to_json(v);
            return j;
        }
        fastmcpp::Json operator()(const fastmcpp::Json& j) const
        {
            return j;
        }
    };
    return std::visit(Visitor{}, value.value);
}

} // namespace fastmcpp::util::schema_type
